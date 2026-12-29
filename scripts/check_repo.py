#!/usr/bin/env python3
"""Fails if the tree has something that must not be published, or a broken link.

    python scripts/check_repo.py                 check this repository
    python scripts/check_repo.py --root FOLDER   check another folder
    python scripts/check_repo.py --names a,b     also look for these private words
    python scripts/check_repo.py --game FOLDER   also compare with a copy of the game (repeatable)
    python scripts/check_repo.py --selfcheck     plant one of each problem and require it to be found

Inside a git repository it looks at tracked and new files. Elsewhere, at every file
except build output, pc/ and ps2/. It only reads. The comparison with the game happens
on your computer: no list of its files or fingerprints is published here.
"""
from __future__ import print_function
import argparse
import fnmatch
import hashlib
import io
import mmap
import os
import re
import subprocess
import sys
import tempfile

try:
    from urllib.parse import unquote
except ImportError:
    from urllib import unquote

LIMIT = 8 * 1024 * 1024
FOLDERS = ('pc', 'ps2', 'docs/raw', 'USM_src_code-main', 'USM_src_code-fork', 'usm-debug-menu-master',
           'USMProject/mods', 'openusm/mods', 'actividades', 'Logos de hardware')
GAME = ('.pcpack', '.pak', '.wbk', '.bik', '.iso', '.p2s', '.dds', '.pcanim', '.pcmesh', '.pcskel', '.usm', '.asi',
        '.xbpack', '.gcpack', '.ps2pack', '.dmp', '.mdmp')
PROGRAMS = ('.exe', '.dll', '.lib', '.obj', '.o', '.a', '.so', '.pdb', '.exp', '.ilk', '.pyc', '.spv')
LEFTOVERS = ('.log', '.bak', '.orig', '.rej', '.tmp', '.bmp', '.zip', '.7z', '.rar', '.mp4', '.gif', '.jpg', '.jpeg', '.pdf')
# Only example assets, the manager icon and selected website screenshots are allowed.
BINARY = re.compile(
    r'^(?:USMProject/mods_examples/[^/]+/[^/]+\.(?:png|wav|glb|ttf)|modtool/src/icon\.ico|docs/media/mod-manager\.png|'
    r'docs/media/screenshots/(?=[a-z0-9-]{1,48}\.jpg\Z)[a-z0-9]+(?:-[a-z0-9]+)*\.jpg)\Z')
# Formats that only the game (or a program) has. They are looked for in the whole of every binary file.
MAGIC = ((b'\x0e\0\0\0M\x02\0\0', 'a pack of the game'), (b'WAVEBK1', 'a sound bank of the game'), (b'DDS |\0\0\0', 'a DDS texture'),
         (b'BIKi', 'a Bink movie'), (b'BIKh', 'a Bink movie'), (b'KB2', 'a Bink movie'), (b'cannot be run in DOS mode', 'a Windows program'),
         (b'\x7fELF', 'a Linux program'))
START = ((b'MZ', 'a Windows program'), (b'BIK', 'a Bink movie'), (b'PK\x03\x04', 'a compressed file'), (b'\x89PNG', 'an image'), (b'RIFF', 'a sound'),
         (b'glTF', 'a model'), (b'\xff\xd8\xff', 'an image'), (b'OggS', 'a sound'), (b'ID3', 'a sound'))
RIGHT = {'.png': b'\x89PNG\r\n\x1a\n', '.jpg': b'\xff\xd8\xff', '.wav': b'RIFF', '.glb': b'glTF',
         '.ttf': b'\0\1\0\0', '.ico': b'\0\0\1\0'}
# Data hidden in code: more numbers in a row than this, or a long text without spaces.
NUMBERS = 256
COMMENT = re.compile(r'//[^\n]*|/\*.*?\*/', re.S)
ONLY_NUMBERS = re.compile(r"[0-9a-fA-FxXuUlLzZ.+\-',\s{}()\[\];]{%d,}" % (2 * NUMBERS))
NUMBER = re.compile(r'(?<![0-9A-Za-z_.])\d')
BLOB = re.compile(r'[A-Za-z0-9+/=]{400,}|(?:\\x[0-9a-fA-F]{2}){64,}')
CODE = ('.c', '.cpp', '.h', '.hpp', '.inl', '.inc', '.glsl', '.vert', '.frag', '.comp', '.cs', '.py', '.sh', '.ps1', '.bat', '.cmd', '.json', '.txt', '.cmake')
# Long tables that a person looked at, and what they are. Anything new has to be looked at too.
REVIEWED = (
    (re.compile(r'^USMProject/tools/shaders/compiled(_remaster)?/'), 'our own shaders, translated by scripts/shaders.sh'),
    (re.compile(r'^USMProject/engine/format/pcanim_residual_table\.inc$'),
     'code tables needed to read the animations. The numbers come from the original program: see THIRD_PARTY_NOTICES.md'),
)
TEXT = (
    ('private path', re.compile(r'(?i)\b[a-z]:[\\/]+users[\\/]+(?!(public|default|<|%|\$|\{|\.\.\.|you\b|name\b|user\b))[^\\/\s"\'`<>|]+')),
    ('private path', re.compile(r'(?<![\w.])/(?:home|Users)/(?!(<|\$|\{|you\b|name\b|user\b|runner\b))[A-Za-z0-9_.-]+')),
    ('path of one computer', re.compile(r'(?i)\b[a-z]:[\\/]+openusm\b')),
    ('path of one computer', re.compile(r'/mnt/[a-z]/[A-Za-z]')),
    ('e-mail address', re.compile(r'\b[A-Za-z0-9._%+-]+@(?!example\.|users\.noreply\.)[A-Za-z0-9-]+(?:\.[A-Za-z0-9-]+)*\.[A-Za-z]{2,}\b')),
    ('secret', re.compile(r'\b(gh[pousr]_[A-Za-z0-9]{20,}|github_pat_[A-Za-z0-9_]{20,}|sk-[A-Za-z0-9_-]{24,}|AKIA[0-9A-Z]{16}|AIza[0-9A-Za-z_-]{30,}|xox[abprs]-[0-9A-Za-z-]{10,})')),
    ('secret', re.compile(r'-----BEGIN [A-Z ]*PRIVATE KEY-----')),
)
# A line of a disassembly: "  4599c0:  push ebp", with or without bytes.
ASM = re.compile(r'^\W*(?:0x)?0?0?[0-9a-fA-F]{6,8}\b[:\s|`]+(?:[0-9a-fA-F]{2}\s+)*(?:mov|push|pop|call|jmp|j[a-z]{1,3}|lea|cmp|test|add|sub|xor|and|or|'
                 r'ret|fld|fstp|fmul|fadd|lw|sw|lui|addiu|jal|jalr|jr|lwc1|swc1|nop|beq|bne|movss|movzx|movsx)[a-z]{0,4}\b')
ASM_RUN = 12
LINK = re.compile(r'(!?)\[((?:[^\[\]]|\[[^\]]*\])*)\]\((<[^>]+>|[^()\s]+(?:\([^()\s]*\)[^()\s]*)*)(?:\s+"[^"]*")?\)')
REMASTER = re.compile(r'(^|/)(remaster_(?!files\.txt)[^/]*|enhanced[^/]*|vulkan_(enhanced|rain)[^/]*)(/|$)')


def files_of(root, everything=False):
    if not everything:
        try:
            out = subprocess.run(['git', '-C', root, 'rev-parse', '--show-toplevel'], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
            top = out.stdout.decode('utf-8', 'replace').strip()
            if out.returncode == 0 and os.path.realpath(top) == os.path.realpath(root):
                out = subprocess.run(['git', '-C', root, 'ls-files', '-coz', '--exclude-standard'], stdout=subprocess.PIPE)
                names = out.stdout.decode('utf-8', 'surrogateescape').split('\0')
                return sorted(n for n in set(names) if n and os.path.lexists(os.path.join(root, n)))
        except OSError:
            pass
    found = []
    for folder, dirs, names in os.walk(root):
        rel = os.path.relpath(folder, root).replace(os.sep, '/')
        rel = '' if rel == '.' else rel + '/'
        if not everything:
            dirs[:] = [d for d in dirs if d not in ('.git', '__pycache__') and rel + d not in ('build', 'pc', 'ps2', 'tmp', 'modtool/bin', 'modtool/obj')]
        dirs.sort()
        # A linked folder is not followed: say it exists instead.
        found += [rel + n for n in names] + [rel + d for d in dirs if os.path.islink(os.path.join(folder, d))]
    return sorted(found)


def blank_code(text):
    """Links inside code are examples, not links."""
    text = re.sub(r'(?ms)^(```|~~~).*?^\1[ \t]*$', lambda m: re.sub(r'[^\n]', ' ', m.group(0)), text)
    return re.sub(r'(`+)(?!`)(.+?)(?<!`)\1(?!`)', lambda m: ' ' * len(m.group(0)), text)


def compare(root, seen, games):
    """Files equal to one of the game, and binary files that travel inside one of its files."""
    problems, mine, inside = [], {}, []
    for name in seen:
        path = os.path.join(root, name)
        if os.path.isfile(path) and not os.path.islink(path) and os.path.getsize(path) >= 16:
            mine.setdefault(os.path.getsize(path), []).append(name)
            if BINARY.match(name):
                with open(path, 'rb') as f:
                    data = f.read()
                at = len(data) // 2
                inside.append((name, data[at:at + 48]))
    looked = 0
    for game in games:
        for folder, _, files in os.walk(game):
            for item in files:
                path = os.path.join(folder, item)
                size = os.path.getsize(path)
                looked += 1
                if not size:
                    continue
                with open(path, 'rb') as f:
                    if size in mine:
                        print_ = hashlib.sha256(f.read()).digest()
                        for name in mine[size]:
                            with open(os.path.join(root, name), 'rb') as g:
                                if hashlib.sha256(g.read()).digest() == print_:
                                    problems.append((name, 0, 'is a file of the game'))
                    if size < (1 << 31):
                        view = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
                        for name, piece in inside:
                            if len(set(piece)) > 8 and view.find(piece) >= 0:
                                problems.append((name, 0, 'part of it is inside a file of the game'))
                        view.close()
    return problems, looked


def check(root, names=(), everything=False):
    problems = []
    seen = files_of(root, everything)
    known = set(seen)
    folders = set()
    for name in seen:
        parts = name.split('/')[:-1]
        folders.update('/'.join(parts[:i + 1]) for i in range(len(parts)))
    words = [re.compile(r'(?i)(?<![a-z0-9])' + re.escape(w)) for w in names if w]
    listed = set()
    lister = os.path.join(root, 'USMProject', 'remaster_files.txt')
    if os.path.isfile(lister):
        with io.open(lister, encoding='utf-8') as f:
            listed = set('USMProject/' + line.strip() for line in f if line.strip() and not line.startswith('#'))

    def is_remaster(name):
        return any(fnmatch.fnmatchcase(name, e + '*' if e.endswith('/') else e) for e in listed)

    has_remaster = 'USMProject/tools/remaster_viewer.inl' in known
    if listed:
        for entry in sorted(listed):
            present = entry in known or entry.rstrip('/') in folders or ('*' in entry and any(fnmatch.fnmatchcase(n, entry) for n in known))
            if present != has_remaster:
                problems.append((entry, 0, 'Remaster file ' + ('missing' if has_remaster else 'left in a tree without that edition')))
    counts = dict(files=len(seen), links=0, text=0)
    for name in seen:
        if name.startswith(('port/linux/mingw-include/', 'port/linux/ffmpeg-static/')):  # [linux-port] vendored headers/build inputs, like /third_party/ authors
            continue
        path = os.path.join(root, name)
        low = name.lower()
        ext = os.path.splitext(low)[1]
        allowed_binary = BINARY.match(name)
        if os.path.islink(path):
            problems.append((name, 0, 'link to another place'))
            continue
        for word in words:
            if word.search(name):
                problems.append((name, 0, 'private word in the name'))
        for folder in FOLDERS:
            if low.startswith(folder.lower() + '/'):
                problems.append((name, 0, 'inside a folder that is never published'))
        if ext in GAME or os.path.basename(low).startswith('binkw32'):
            problems.append((name, 0, 'looks like a file of the game'))
        elif ext in PROGRAMS:
            problems.append((name, 0, 'compiled file'))
        elif ext in LEFTOVERS and not allowed_binary:
            problems.append((name, 0, 'leftover or capture'))
        if listed and name.startswith('USMProject/') and REMASTER.search(name[len('USMProject/'):]) and not is_remaster(name):
            problems.append((name, 0, 'belongs to the Remaster but is not in USMProject/remaster_files.txt'))
        size = os.path.getsize(path)
        if size > LIMIT:
            problems.append((name, 0, 'too big: %d bytes' % size))
            continue
        with open(path, 'rb') as f:
            data = f.read()
        try:
            text = None if allowed_binary else data.decode('utf-8')
        except UnicodeDecodeError:
            problems.append((name, 0, 'binary or not UTF-8'))
            text = None
        for magic, what in MAGIC:
            if (text is None or b'\0' in magic) and magic in data:
                problems.append((name, 0, 'contains ' + what))
        if text is None:
            if allowed_binary:
                if not data.startswith(RIGHT[ext]) or (ext == '.jpg' and not data.endswith(b'\xff\xd9')):
                    problems.append((name, 0, 'is not what its extension says'))
            else:
                problems += [(name, 0, 'contains ' + what) for magic, what in START if data.startswith(magic)]
            continue
        if '\0' in text:
            problems.append((name, 0, 'binary'))
            continue
        counts['text'] += 1
        if '\r' in text and ext not in ('.cmd', '.bat', '.ps1'):
            problems.append((name, 0, 'has CRLF line endings'))
        if ext in CODE and not any(p.search(name) for p, _ in REVIEWED):
            bare = COMMENT.sub(lambda m: '\n' * m.group(0).count('\n'), text)
            for match in ONLY_NUMBERS.finditer(bare):
                amount = len(NUMBER.findall(match.group(0)))
                if amount > NUMBERS:
                    problems.append((name, bare.count('\n', 0, match.start()) + 1, '%d numbers in a row: data inside the code?' % amount))
            for match in BLOB.finditer(text):
                problems.append((name, text.count('\n', 0, match.start()) + 1, 'encoded data inside the code?'))
        run = 0
        mine = low.endswith('scripts/check_repo.py')
        for number, line in enumerate(text.split('\n'), 1):
            if ASM.match(line):
                run += 1
                if run == ASM_RUN + 1:
                    problems.append((name, number, 'long disassembly listing'))
            elif line.strip():
                run = 0
            if not mine:
                for what, pattern in TEXT:
                    if pattern.search(line) and not (what == 'e-mail address' and '/third_party/' in name):  # their authors signed them
                        problems.append((name, number, what + ': ' + pattern.search(line).group(0)[:60]))
            for word in words:
                if word.search(line):
                    problems.append((name, number, 'private word'))
        if ext == '.md':
            clean = blank_code(text)
            for match in LINK.finditer(clean):
                target = match.group(3).strip('<>')
                if re.match(r'(?i)[a-z][a-z0-9+.-]*:', target) or target.startswith('#'):
                    continue
                counts['links'] += 1
                target = unquote(target.split('#')[0].split('?')[0])
                full = os.path.normpath(os.path.join(os.path.dirname(name), target)).replace(os.sep, '/')
                if full not in known and full.rstrip('/') not in folders and full != '.':
                    problems.append((name, clean.count('\n', 0, match.start()) + 1, 'broken link: ' + target))
    return problems, counts


def selfcheck():
    """Each planted problem has to be found, and a clean tree has to pass."""
    join = ''.join
    jpeg = b'\xff\xd8\xff\xe0\0\x10JFIF\0\x01\x01\0\0\x01\0\x01\0\0\xff\xd9'
    planted = (
        ('pc/a.txt', b'x', 'never published'), ('x/A.PCPACK', b'x', 'file of the game'), ('x/binkw32.txt', b'x', 'file of the game'),
        ('x/a.exe', b'MZ', 'compiled'), ('x/a.log', b'x', 'leftover'), ('x/a.dat', b'MZ\x90\0\xff', 'Windows program'),
        ('x/pack.dat', b'\xffzz\x0e\0\0\0M\x02\0\0zz', 'pack of the game'), ('x/bank.txt', b'\xffWAVEBK11', 'sound bank'),
        ('USMProject/mods_examples/a/b.png', b'DDS |\0\0\0', 'DDS texture'), ('USMProject/mods_examples/a/c.png', b'RIFF', 'extension'),
        ('docs/media/scene.jpg', jpeg, 'leftover'),
        ('docs/media/screenshots/scene_1.jpg', jpeg, 'leftover'),
        ('docs/media/screenshots/scene-2.jpg', jpeg[:-2], 'extension'),
        ('docs/media/screenshots/scene-3.jpg', b'DDS |\0\0\0', 'DDS texture'),
        ('docs/media/screenshots/zzprivate.jpg', jpeg, 'private word'),
        ('x/table.h', b'int a[] = {' + b'0x12, 7,\n' * NUMBERS + b'};', 'numbers in a row'), ('x/blob.py', b'A = "' + b'QUJD' * 120 + b'"', 'encoded data'),
        ('x/b.dat', b'\xff\xfe\0', 'not UTF-8'), ('x/big.txt', b'a' * (LIMIT + 1), 'too big'),
        ('x/p.txt', join(['C:', '\\Us', 'ers\\someone\\x']).encode(), 'private path'),
        ('x/h.txt', join(['/ho', 'me/someone/x']).encode(), 'private path'),
        ('x/o.txt', join(['D:', '\\Open', 'USM\\usm']).encode(), 'one computer'),
        ('x/m.txt', join(['someone', '@', 'mail.com']).encode(), 'e-mail'),
        ('x/s.txt', join(['gh', 'p_', 'a1' * 18]).encode(), 'secret'),
        ('x/w.txt', b'by zzprivate', 'private word'), ('x/c.txt', b'a\r\nb\r\n', 'CRLF'),
        ('x/asm.md', b'  4599c0:\tpush   ebp\n' * (ASM_RUN + 1), 'disassembly'),
        ('x/l.md', b'[a](nothing.md)', 'broken link'),
        ('USMProject/tools/remaster_new.inl', b'x', 'not in USMProject/remaster_files.txt'),
    )
    good = 0
    with tempfile.TemporaryDirectory() as root:
        def put(name, data):
            path = os.path.join(root, name)
            if not os.path.isdir(os.path.dirname(path)):
                os.makedirs(os.path.dirname(path))
            with open(path, 'wb') as f:
                f.write(data)
        put('README.md', b'[a](x/ok.md) `[no](link.md)`\n')
        put('x/ok.md', b'  4599c0:\tpush   ebp\n' * ASM_RUN)
        put('USMProject/remaster_files.txt', b'tools/remaster_viewer.inl\n')
        put('docs/media/screenshots/scene-1.jpg', jpeg)
        clean = check(root, ['zzprivate'], True)[0]
        print('clean tree: %s' % ('pass' if not clean else 'FAIL %r' % clean))
        good += not clean
        for name, data, expected in planted:
            put(name, data)
            found = [p for p in check(root, ['zzprivate'], True)[0] if p[0] == name and expected in p[2]]
            print('%-34s %s' % (name, 'found' if found else 'NOT FOUND'))
            good += bool(found)
            os.remove(os.path.join(root, name))
        with tempfile.TemporaryDirectory() as game:
            unique = bytes(bytearray(range(1, 200)))
            with open(os.path.join(game, 'one.bin'), 'wb') as f:
                f.write(unique)
            with open(os.path.join(game, 'two.bin'), 'wb') as f:
                f.write(b'zz' + unique[::-1] + b'zz')
            put('x/renamed.txt', unique)
            put('USMProject/mods_examples/a/d.png', unique[::-1])
            found = compare(root, files_of(root, True), [game])[0]
            for name, expected in (('x/renamed.txt', 'is a file of the game'), ('USMProject/mods_examples/a/d.png', 'inside a file')):
                hit = any(p[0] == name and expected in p[2] for p in found)
                print('%-34s %s' % (name, 'found' if hit else 'NOT FOUND'))
                good += hit
            clean = len(found) == 2
            print('only those two: %s' % clean)
            good += clean
    total = len(planted) + 4
    print('SELFCHECK %d/%d' % (good, total))
    return 0 if good == total else 1


def main():
    if hasattr(sys.stdout, 'reconfigure'):
        sys.stdout.reconfigure(errors='backslashreplace')
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--root', default=os.path.join(os.path.dirname(os.path.abspath(__file__)), '..'))
    parser.add_argument('--names', default='')
    parser.add_argument('--all', action='store_true', help='look at every file, also build output and pc/')
    parser.add_argument('--game', action='append', default=[], metavar='FOLDER')
    parser.add_argument('--selfcheck', action='store_true')
    args = parser.parse_args()
    if args.selfcheck:
        return selfcheck()
    problems, counts = check(os.path.abspath(args.root), [n.strip() for n in args.names.split(',')], args.all)
    root = os.path.abspath(args.root)
    for game in args.game:
        if not os.path.isdir(game):
            problems.append((game, 0, 'the folder to compare with does not exist'))
    if args.game:
        equal, looked = compare(root, files_of(root, args.all), args.game)
        problems += equal
        print('Compared with %d files of the game.' % looked)
        if not looked:
            problems.append(('--game', 0, 'nothing to compare with'))
    for name, line, what in problems[:200]:
        print('%s%s  %s' % (name, ':%d' % line if line else '', what))
    if len(problems) > 200:
        print('... and %d more' % (len(problems) - 200))
    print('%d files, %d of text, %d links. %s' % (counts['files'], counts['text'], counts['links'],
                                                 'PROBLEMS: %d' % len(problems) if problems else 'OK'))
    if not counts['files']:
        print('Nothing was checked.')
        return 2
    return 1 if problems else 0


if __name__ == '__main__':
    sys.exit(main())
