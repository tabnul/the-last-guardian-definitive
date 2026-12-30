# SPDX-License-Identifier: GPL-2.0-or-later
"""One tool per job (tools/README.md): every script under port/ that starts the game is on the list below, with its job. A new one
that is not on it fails here, so a second tool for a job that already has one is noticed. Nothing is started by this test.

Counted as a start (comments, docstrings and printed text do not count):
  - Python: a process call (subprocess, os.system, os.exec*, a .start() method, runpy) whose command is the game program, the
    installed "Play The Last Guardian.exe", tlg_run.py, any program with --play, or a tool of the list; and any use of a
    function of IN_PROCESS (tlg_run.launch and the like).
  - Shell, PowerShell and batch: the same names where a command stands, or behind an interpreter or a wrapper.
The game program with a flag of HELPER_FLAGS only does a small job (pack an archive, read the CPU) and is not a start.
Not seen: a program name that comes from an argument, a file or another module; a name put together from pieces; other languages."""
import ast
import os
import re
import unittest

from paths import ROOT

REPO = ROOT.parent
FAKED = 'unit test: the process start is replaced, no game runs'

# path from the repository's top folder -> which job it does (one tool per job: port/tools/README.md)
APPROVED = {
    # what the player uses
    'port/launcher/tlg_run.py': 'the launcher\'s runner: the one place that starts the game program',
    'port/launcher/tlg_launcher.py': 'launcher: the Play button and --play',
    'port/launcher/benchmark.py': 'launcher: the Benchmark page',
    'port/launcher/game_image.py': 'launcher: the game program as archive tool (its flags come from the caller), no game',
    'port/launcher-qml/backend.py': 'new launcher: the Play button',
    'port/launcher-qml/main.py': 'new launcher: --play',
    # comparable pictures of a scene
    'port/tools/vkb-sweep/shot.py': 'pictures: one scene',
    'port/tools/vkb-sweep/sweep.py': 'pictures: a list of scenes, through shot.py',
    'port/tools/vkb-sweep/gate.py': 'pictures: pass or fail against a baseline, through shot.py',
    'port/tools/vkb-sweep/threadcheck.py': 'pictures: threaded against serial, through shot.py',
    'port/tests/test_picture_gate.py': 'unit test of gate.py: calls gate.check with a stand-in, no game',
    # crashes, loading and FPS per scene
    'port/tools/scene-check/scene_check.py': 'scene check',
    # start-up with a settings combination
    'port/tools/startup-check/startup_check.py': 'start-up check: the settings table',
    'port/tools/startup-check/startup_game.py': 'start-up check: one start of the game',
    # developer sessions
    'port/tools/dev/play_start.ps1': 'developer session: start with the debug server',
    'port/tools/dev/vkb_run.ps1': 'developer session: one run and its counters, through play_start.ps1',
    'port/tools/dev/vkb_run_snapshots.ps1': 'developer session: the same with numbered snapshots, through play_start.ps1',
    'port/tools/dev/wall_ledger.ps1': 'developer session: where the time of a frame goes, through play_start.ps1',
    # tests of the code above
    'port/tests/test_launcher_detach.py': FAKED,
    'port/tests/test_recomplauncher.py': FAKED,
    'port/tests/test_startup_check.py': 'unit test: starts a renamed ping.exe, no game runs',
    'port/tests/test_userdata.py': FAKED,
}

SUFFIXES = ('.py', '.ps1', '.sh', '.bat', '.cmd')
SKIP = ('out', 'dist', 'third_party', '__pycache__', 'node_modules', 'user')

PROGRAMS = ('tlg-probe', 'tlg-play', 'Play The Last Guardian')     # with or without .exe
SCRIPTS = {'tlg_run.py', 'run_tlg.sh'} | {path.rsplit('/', 1)[1] for path in APPROVED if path.startswith('port/tools/')}
HELPER_FLAGS = ('--zar-', '--cpu-', '--import-shaders', '--portable-recipes', '--keys-from-portable', '--same-permutation')
# module -> names in it that start the game
IN_PROCESS = {'tlg_run': ('launch', 'main'), 'benchmark': ('Sweep',), 'startup_game': ('Game',), 'startup_check': ('Run', 'do_line', 'main'),
              'shot': ('Game', 'take', 'main'), 'gate': ('one_take', 'baseline', 'check', 'main'), 'sweep': ('main',), 'threadcheck': ('main',)}

# --- Python -------------------------------------------------------------------------------------------------------

PROCESS_CALL = re.compile(r'(Popen|run|call|check_call|check_output|getoutput|getstatusoutput|system|popen|startfile|start|run_path|run_module'
                          r'|create_subprocess_(exec|shell)|exec[lv]p?e?|spawn[lv]p?e?)$')
SHELLS = ('powershell', 'pwsh', 'cmd', 'bash', 'sh')
WRAPPERS = ('nohup', 'env', 'timeout', 'gdb', 'xvfb-run', 'wine', 'strace', 'sudo', 'nice', 'taskset')
LOOKERS = ('git', 'grep', 'pgrep', 'pkill', 'tasklist', 'taskkill', 'ls', 'cp')     # these only look at a file or a process


def base(text):
    """The last part of a path, without .exe."""
    return re.sub(r'\.exe$', '', re.split(r'[\\/]', text.strip())[-1], flags=re.I)


class PythonFile:
    def __init__(self, text):
        self.tree, self.values, self.modules, self.taken = ast.parse(text), {}, {}, {}
        for node in ast.walk(self.tree):
            if isinstance(node, (ast.Assign, ast.AnnAssign, ast.AugAssign)) and node.value is not None:
                for target in node.targets if isinstance(node, ast.Assign) else [node.target]:
                    name = target.id if isinstance(target, ast.Name) else target.attr if isinstance(target, ast.Attribute) else None
                    if name:
                        self.values.setdefault(name, []).append(node.value)
            elif isinstance(node, ast.Import):
                self.modules.update({a.asname or a.name: a.name for a in node.names})
            elif isinstance(node, ast.ImportFrom):
                self.taken.update({a.asname or a.name: (node.module, a.name) for a in node.names})

    def known(self, node, seen):
        """The name of a variable of this file (self.X counts as X) that was not followed yet, or None."""
        own = isinstance(node, ast.Attribute) and isinstance(node.value, ast.Name) and node.value.id in ('self', 'cls')
        name = node.id if isinstance(node, ast.Name) else node.attr if own else None
        return name if name in self.values and name not in seen else None

    def strings(self, node, seen=None):
        """Every text inside an expression, variables of this file followed (each one once)."""
        seen = set() if seen is None else seen
        if isinstance(node, ast.Constant):
            return [node.value] if isinstance(node.value, str) else []
        name = self.known(node, seen)
        if name:
            seen.add(name)
        return [s for child in (self.values[name] if name else ast.iter_child_nodes(node)) for s in self.strings(child, seen)]

    def commands(self, node, seen=None):
        """The commands an argument can stand for, each as a list of elements."""
        seen = set() if seen is None else seen
        name = self.known(node, seen)
        if name:
            seen.add(name)
            return [c for value in self.values[name] for c in self.commands(value, seen)]
        if isinstance(node, (ast.List, ast.Tuple)):
            return [[e.value if isinstance(e, ast.Starred) else e for e in node.elts]]
        if isinstance(node, ast.BinOp) and isinstance(node.op, ast.Add):
            left, right = self.commands(node.left, seen), self.commands(node.right, seen)
            return [a + b for a in left for b in right]
        if isinstance(node, ast.IfExp):
            return self.commands(node.body, seen) + self.commands(node.orelse, seen)
        return [[node]]

    def starts(self):
        found = []
        for node in ast.walk(self.tree):
            if isinstance(node, ast.Attribute) and isinstance(node.value, ast.Name):
                if node.attr in IN_PROCESS.get(self.modules.get(node.value.id), ()):
                    found.append((node.lineno, f'{node.value.id}.{node.attr}'))
            elif isinstance(node, ast.Name) and isinstance(node.ctx, ast.Load) and node.id in self.taken:
                module, name = self.taken[node.id]
                if name in IN_PROCESS.get(module, ()):
                    found.append((node.lineno, f'{module}.{name}'))
            elif isinstance(node, ast.Call):
                called = node.func.attr if isinstance(node.func, ast.Attribute) else node.func.id if isinstance(node.func, ast.Name) else ''
                if PROCESS_CALL.match(called):
                    given = node.args[:1] + [k.value for k in node.keywords if k.arg in ('args', 'executable')]
                    commands = [c for a in given for c in self.commands(a)]
                    if called.startswith(('exec', 'spawn', 'create_subprocess_exec')):
                        commands += [[e] for e in node.args] + [list(node.args)]
                    found += [(node.lineno, why) for why in map(self.judge, commands) if why]
        return found

    def judge(self, command):
        """What a command starts, or None."""
        words = [self.strings(e) for e in command]
        if not words:
            return None
        program = {base(s) for s in words[0]}
        flat = [s for w in words for s in w]
        if program & set(LOOKERS):
            return None
        if len(command) == 1 or program & set(SHELLS):
            for w in words:
                hit = shell_starts(''.join(w), '.sh') or shell_starts(' '.join(w), '.sh')
                if hit:
                    return hit[0][1]
        if '--play' in flat:
            return '--play'
        for script in flat:
            if base(script) in SCRIPTS:
                return base(script)
        if '-m' in flat and 'tlg_run' in flat:
            return '-m tlg_run'
        where = flat if program & set(WRAPPERS) else words[0]
        if any(base(s) in PROGRAMS for s in where) and not any(s.startswith(HELPER_FLAGS) for s in flat):
            return next(base(s) for s in where if base(s) in PROGRAMS)
        return None


# --- shell, PowerShell, batch -------------------------------------------------------------------------------------

NAMES = r'(?P<what>' + '|'.join(
    [r'(?:tlg-probe|tlg-play|Play (?:The Last Guardian|\$\{?PORT_NAME\}?))(?:\.exe)?'] + [re.escape(s) for s in sorted(SCRIPTS)]) + ')'
END = r'(?=["\'`\s;|&)]|$)'
# where a command begins: line start, after a separator or keyword (and NAME=value words), or anywhere behind a wrapper
COMMAND = (r'(?:(?:^|[;&|{]|(?<![=@])\(|(?<![\w-])(?:then|do|else|if|while|!)\s)\s*@?(?:\w+=\S*\s+)*'
           r'|(?<![\w-])(?:exec|nohup|timeout|env|gdb|xvfb-run|wine|sudo|start|call|Start-Process|-FilePath)\s(?:[^;|\n]*?\s)?)')
DIRECT = re.compile(COMMAND + r'(?:"[^"\n]*?|\'[^\'\n]*?|[^\s"\';|&=]*?)(?<![\w-])' + NAMES + END, re.I)
BEHIND = re.compile(r'(?:(?<![\w./\\-])|(?<=[/\\]))(?:python[\d.w]*|py|bash|sh|powershell|pwsh|-File)(?:\.exe)?["\']?\s[^;|\n]*?(?<![\w-])'
                    + NAMES + END, re.I)
PLAY = re.compile(COMMAND + r'\S[^;|\n]*\s--play' + END)
ASSIGN = re.compile(r'^\s*(?:(?:export|local|readonly)\s+)?(?:set\s+"?(?P<cmd>\w+)=|\$(?P<ps>\w+)\s*=\s*|(?P<sh>\w+)=)(?P<value>[^\n;]+)', re.M | re.I)
CMDLET = re.compile(r'(?!Join-Path|Resolve-Path)[a-z]+-[a-z]+\s', re.I)     # its result is no program name
PRINTED = re.compile(r'(?<![\w-])(?:echo|printf|Write-Host|Write-Output|Write-Error|throw)\b[^\n]*', re.I)


def shell_code(text, suffix):
    """The script without comments and printed text, continued lines joined, variables that hold one of the names filled in."""
    if suffix in ('.bat', '.cmd'):
        text = re.sub(r'(?im)^\s*@?(?:rem\b|::).*$', '', text)
        text = re.sub(r'\^\r?\n', ' ', text)
    else:
        text = re.sub(r'(?s)<#.*?#>', '', text) if suffix == '.ps1' else text
        text = re.sub(r'(?m)(^|\s)#.*$', r'\1', text)
        text = re.sub(r'[`\\]\r?\n', ' ', text)
    text = PRINTED.sub('', text)
    for m in list(ASSIGN.finditer(text)):
        name, value = m['cmd'] or m['ps'] or m['sh'], m['value'].strip()
        held = re.search(r'(?<![\w-])' + NAMES + END, value, re.I)
        if held and not value.startswith(('(', '@(', '$(')) and not CMDLET.match(value):
            text = re.sub(r'\$\{' + name + r'\}|\$' + name + r'\b|%' + name + '%', lambda _, what=held['what']: what, text)
    return text


def shell_starts(text, suffix):
    found, code = [], shell_code(text, suffix)
    for n, line in enumerate(code.splitlines(), 1):
        for pattern in (DIRECT, BEHIND):
            m = pattern.search(line)
            if m and not any(flag in line[m.end():] for flag in HELPER_FLAGS):
                found.append((n, m['what']))
                break
        else:
            if PLAY.search(line):
                found.append((n, '--play'))
    return found


# --- the scan -----------------------------------------------------------------------------------------------------

def starts(text, suffix):
    """[(line, what is started)] of one script. The line of a shell script can be off after a continued line."""
    return PythonFile(text).starts() if suffix == '.py' else shell_starts(text, suffix)


def script_files():
    for folder, dirs, files in os.walk(ROOT):
        dirs[:] = [d for d in dirs if d not in SKIP and not d.startswith(('build', '.'))]
        for name in files:
            if name.lower().endswith(SUFFIXES):
                yield os.path.join(folder, name)


def scan():
    found = {}
    for path in script_files():
        with open(path, encoding='utf-8-sig', errors='replace') as f:
            hits = starts(f.read(), os.path.splitext(path)[1].lower())
        if hits:
            found[os.path.relpath(path, REPO).replace(os.sep, '/')] = hits
    return found


def problems(found, approved, exists):
    """What is wrong between the scripts that start the game and the list."""
    out = [f'a new script starts the game: {path} (line {found[path][0][0]}: {found[path][0][1]}). One tool per job: see port/tools/README.md; '
           'extend the listed tool or add it to APPROVED in port/tests/test_game_launchers.py with its job' for path in sorted(set(found) - set(approved))]
    for path in sorted(set(approved) - set(found)):
        why = 'no longer starts the game' if exists(path) else 'no longer exists'
        out.append(f'stale entry: {path} {why}. Take it out of APPROVED in port/tests/test_game_launchers.py')
    return out


class GameLaunchers(unittest.TestCase):
    def test_only_the_listed_scripts_start_the_game(self):
        wrong = problems(scan(), APPROVED, lambda path: (REPO / path).is_file())
        self.assertFalse(wrong, '\n' + '\n'.join(wrong))

    def test_every_entry_names_its_job(self):
        self.assertEqual([], [path for path, job in APPROVED.items() if not job.strip()])


class Scanner(unittest.TestCase):
    """The scan itself, on made-up scripts."""
    STARTS = {
        '.py': (
            'import subprocess, sys\nsubprocess.Popen([sys.executable, "launcher/tlg_run.py"])',
            'import os, subprocess\nEXE = os.path.join("out", "tlg-probe.exe")\ncmd = [EXE, "--app0", "x"]\nsubprocess.run(cmd)',
            'from subprocess import run\nrun(["C:/games/Play The Last Guardian.exe"])',
            'import subprocess, sys\nclass A:\n    COMMAND = (sys.executable, "tlg_run.py")\n    def go(self): self.job.start(self.COMMAND)',
            'import os\nos.system("python launcher/tlg_run.py 60")',
            'import subprocess\nsubprocess.run(["bash", "-c", "cd x && ./out/tlg-probe game.bin"])',
            'import subprocess\nsubprocess.run(["timeout", "60", "out/tlg-probe", "game.bin"])',
            'import subprocess, sys\nsubprocess.run([sys.executable, "tlg_launcher.py", "--play"])',
            'import subprocess, sys\nsubprocess.run([sys.executable, "../vkb-sweep/shot.py", "out"])',   # a wrapper of a listed tool
            'import tlg_run as t\nt.launch({})',
            'from tlg_run import launch\nlaunch({})',
            'import startup_game as game\nclass Mine(game.Game): pass',
        ),
        '.sh': (
            'exec python3 "$(dirname -- "$(realpath -- "$0")")/port/launcher/tlg_run.py" "$@"',
            'TLG_VKB=1 ./out/tlg-probe out/boot-linked.bin --app0 "$1"',
            'exe=$PWD/out/tlg-probe\nif true; then\n  "$exe" game.bin\nfi',
            'timeout 60 xvfb-run -a \\\n  out/tlg-probe game.bin',
            './tlg.AppImage --play',
        ),
        '.ps1': (
            'Start-Process -FilePath python -ArgumentList "`"$Port\\launcher\\tlg_run.py`"" -PassThru',
            '$exe = Join-Path $Out \'tlg-probe.exe\'\n& $exe game.bin',
            '& "$PSScriptRoot\\play_start.ps1" -Headless | Out-Null',
            '& "D:\\Games\\Play The Last Guardian.exe"',
        ),
        '.cmd': (
            'cd /d %~dp0..\\..\nout\\devenv\\Scripts\\python launcher\\tlg_run.py',
            'start "" "Play The Last Guardian.exe"',
            'set EXE=out\\tlg-probe.exe\n%EXE% game.bin',
        ),
    }
    QUIET = {
        '.py': (
            '"""Runs next to tlg-probe: python launcher/tlg_run.py"""\n# subprocess.run(["tlg-probe.exe"])\nprint("start tlg-probe.exe")',
            'import subprocess\nsubprocess.run(["tasklist", "/FI", "IMAGENAME eq tlg-probe.exe"])\nsubprocess.run(["pgrep", "-x", "tlg-probe"])',
            'import subprocess\nsubprocess.run(["powershell", "-Command", "Get-Process tlg-probe -ErrorAction SilentlyContinue | Stop-Process"])',
            'import subprocess\nsubprocess.run(["out/tlg-probe", "--zar-pack", "a", "b"])',
            'import subprocess\nexe = "out/tlg-probe.exe"\nsubprocess.run(["llvm-symbolizer", "--obj=" + exe])',
            'import tlg_run\ntlg_run.read_ini("tlg.ini")\nFILES = ("launcher/tlg_run.py", "x")',
            'import subprocess, sys\nsubprocess.Popen([sys.executable, "tlg_launcher.py"])',   # the launcher window, not the game
        ),
        '.sh': (
            '# ./out/tlg-probe game.bin\necho "Built $PWD/out/tlg-probe"\n[[ -f out/tlg-probe ]] || exit 1',
            'cp out/gpu/tlg-probe.exe out/\nstrip -o "$dest/out/tlg-probe" out/tlg-probe\nldd out/tlg-probe | awk 1',
            'ninja -C out/gpu tlg-probe tlg-play\nqueue=("$dest/out/tlg-probe.exe" x)',
            'out/tlg-probe --cpu-features',
        ),
        '.ps1': (
            '<# & "x\\play_start.ps1" #>\n# & .\\play_start.ps1\nGet-Process -Name \'tlg-probe\' | Stop-Process -Force',
            '$Targets = @(\'tlg-probe\', \'tlg-play\')',
            '$p = Get-Process tlg-probe | Select-Object -First 1\nif ($p) { $p.Id }',
        ),
        '.cmd': ('rem python launcher\\tlg_run.py\n:: tlg-probe.exe\ncopy out\\gpu\\tlg-probe.exe out',),
    }

    def test_finds_every_way_to_start(self):
        for suffix, texts in self.STARTS.items():
            for text in texts:
                with self.subTest(suffix=suffix, text=text):
                    self.assertTrue(starts(text, suffix))

    def test_a_mention_is_no_start(self):
        for suffix, texts in self.QUIET.items():
            for text in texts:
                with self.subTest(suffix=suffix, text=text):
                    self.assertEqual([], starts(text, suffix))

    def test_messages(self):
        approved = {'port/a.py': 'job', 'port/gone.py': 'job', 'port/quiet.py': 'job'}
        wrong = problems({'port/a.py': [(1, 'x')], 'port/new.py': [(7, 'tlg_run.py')]}, approved, lambda path: path != 'port/gone.py')
        self.assertEqual(3, len(wrong))
        self.assertIn('a new script starts the game: port/new.py (line 7: tlg_run.py). One tool per job: see port/tools/README.md', wrong[0])
        self.assertIn('port/gone.py no longer exists', wrong[1])
        self.assertIn('port/quiet.py no longer starts the game', wrong[2])


if __name__ == '__main__':
    unittest.main()
