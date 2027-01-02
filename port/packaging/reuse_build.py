#!/usr/bin/env python3
"""One build for the same code: a pull request to master and a release take the packages that the
push to integration built and tested (.github/workflows/build.yml).

    reuse_build.py find --repo OWNER/NAME --tree TREE     which build has exactly this code
    reuse_build.py stamp --dist DIR --version TAG --commit SHA --built SHA

find: the code is the same when git's ids are the same: every file, the submodules and the workflow
itself. Only the documents whose change starts no build (paths-ignore in the workflow) may differ; no
package contains them. Only a push to integration of this repository counts, so never a build of a fork. A build that
still runs is waited for. Prints run=<id> and built=<commit>; both stay empty when there is none, and on
any trouble with GitHub: the workflow then builds as usual.

stamp: the package says in its VERSION file which version it is. That file gets the release's name and
commit; the new package is then read back, and every other file must be as it was.
"""
import argparse
import hashlib
import io
import json
import os
import subprocess
import sys
import tarfile
import time
import zipfile

WORKFLOW = 'build.yml'
BRANCH = 'integration'
WINDOWS = 'tlg-windows-x86_64'
LINUX = 'tlg-linux-x86_64'
PACKAGES = (WINDOWS, LINUX)  # the artifacts of a run; each holds one file: the name + .zip or .tar.gz
WAIT_STEP = 30               # seconds between two looks at a build that still runs
WAIT_LIMIT = 60 * 60
LOOK_BACK = 40               # the newest builds to compare with


def say(text):
    print(text, file=sys.stderr, flush=True)


def ask_github(path):
    for attempt in range(3):
        answer = subprocess.run(['gh', 'api', path], capture_output=True, text=True, encoding='utf-8')
        if answer.returncode == 0:
            return json.loads(answer.stdout)
        say(f'GitHub did not answer ({path}): {answer.stderr.strip()}')
        time.sleep(5 * (attempt + 1))
    raise OSError(f'no answer from GitHub for {path}')


def without_documents(entries):
    """What a build depends on, from the (name, id) pairs of the top folder."""
    return frozenset((name, number) for name, number in entries if name != 'docs' and not name.endswith('.md'))


def code_here(tree):
    """without_documents of a tree in this checkout."""
    lines = subprocess.run(['git', 'ls-tree', tree], capture_output=True, text=True, encoding='utf-8',
                           check=True).stdout.splitlines()
    return without_documents((line.split('\t', 1)[1], line.split()[2]) for line in lines)


def usable(runs, repo):
    """The builds that may be used when their code is the same, newest first."""
    return [run for run in sorted(runs, key=lambda run: run['id'], reverse=True)
            if run['event'] == 'push' and run['head_branch'] == BRANCH
            and (run.get('head_repository') or {}).get('full_name') == repo and run.get('head_commit')
            and (run['status'] != 'completed' or run['conclusion'] == 'success')][:LOOK_BACK]


def has_packages(artifacts):
    return set(PACKAGES) <= {item['name'] for item in artifacts if not item['expired']}


def find(repo, code, ask=ask_github, sleep=time.sleep, limit=WAIT_LIMIT):
    """The build to use, or None. code: what without_documents gives for the code to build."""
    waited, known = 0, {}

    def same_code(run):
        tree = run['head_commit']['tree_id']
        if tree not in known:
            entries = ask(f'repos/{repo}/git/trees/{tree}')['tree']
            known[tree] = without_documents((entry['path'], entry['sha']) for entry in entries)
        return known[tree] == code

    while True:
        answer = ask(f'repos/{repo}/actions/workflows/{WORKFLOW}/runs?branch={BRANCH}&event=push&per_page=100')
        runs = [run for run in usable(answer['workflow_runs'], repo) if same_code(run)]
        for run in runs:
            if run['status'] == 'completed':
                if has_packages(ask(f'repos/{repo}/actions/runs/{run["id"]}/artifacts')['artifacts']):
                    return run
                say(f'Build {run["id"]} has the same code, but its packages are gone.')
        running = [run for run in runs if run['status'] != 'completed']
        if not running:
            return None
        if waited >= limit:
            say(f'Build {running[0]["id"]} still runs after {limit // 60} minutes: not waiting any longer.')
            return None
        if not waited:
            say(f'Build {running[0]["id"]} has the same code and still runs: waiting for it.')
        sleep(WAIT_STEP)
        waited += WAIT_STEP


def version_text(name, commit):
    return f'{name}\ncommit {commit}\n'.encode()


def check_built(text, built):
    """The package must come from the build that was found."""
    lines = text.decode('utf-8').splitlines()
    if len(lines) != 2 or lines[1] != f'commit {built}':
        raise ValueError(f'this package is not from commit {built}: VERSION says {lines}')


# Windows' Compress-Archive writes names with backslashes. orig_filename is the name as it is in the
# file; filename differs between Python on Windows and on Linux.
def zip_contents(path):
    with zipfile.ZipFile(path) as package:
        return [(item.orig_filename, item.external_attr, item.date_time, hashlib.sha256(package.read(item)).hexdigest())
                for item in package.infolist()]


def tar_contents(path):
    found = []
    with tarfile.open(path, 'r:gz') as package:
        for item in package:
            data = package.extractfile(item).read() if item.isreg() else b''
            found.append((item.name, item.type, item.mode, item.uid, item.gid, item.mtime, item.linkname,
                          hashlib.sha256(data).hexdigest()))
    return found


def stamp_zip(old, new, version_file, text, built):
    with zipfile.ZipFile(old) as source, zipfile.ZipFile(new, 'w', zipfile.ZIP_DEFLATED) as target:
        for item in source.infolist():
            data = source.read(item)
            if item.orig_filename.replace('\\', '/') == version_file:
                check_built(data, built)
                data = text
            entry = zipfile.ZipInfo(item.orig_filename, item.date_time)
            entry.filename = item.orig_filename
            entry.create_system, entry.compress_type = item.create_system, item.compress_type
            target.writestr(entry, data)
            entry.external_attr = item.external_attr  # after writestr, which replaces a 0


def stamp_tar(old, new, version_file, text, built):
    with tarfile.open(old, 'r:gz') as source, tarfile.open(new, 'w:gz', format=tarfile.GNU_FORMAT) as target:
        for item in source:
            data = source.extractfile(item) if item.isreg() else None
            if item.name == version_file:
                check_built(data.read(), built)
                data, item.size = io.BytesIO(text), len(text)
            target.addfile(item, data)


def stamp(path, top, name, commit, built):
    """Give the package at path (top: its one folder) the version name and commit."""
    is_zip = path.endswith('.zip')
    version_file, text, new = f'{top}/VERSION', version_text(name, commit), path + '.new'
    (stamp_zip if is_zip else stamp_tar)(path, new, version_file, text, built)
    contents = zip_contents if is_zip else tar_contents
    before, after = contents(path), contents(new)
    changed = [new_entry for old_entry, new_entry in zip(before, after) if old_entry != new_entry]
    if [entry[:-1] for entry in before] != [entry[:-1] for entry in after] or len(changed) != 1 \
            or changed[0][0].replace('\\', '/') != version_file or changed[0][-1] != hashlib.sha256(text).hexdigest():
        raise ValueError(f'{path}: not just the version changed: {[entry[0] for entry in changed[:5]]}')
    os.replace(new, path)
    say(f'{os.path.basename(path)}: {len(after)} entries, only VERSION changed: {name}, commit {commit}')


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    jobs = parser.add_subparsers(dest='job', required=True)
    job = jobs.add_parser('find')
    job.add_argument('--repo', required=True)
    job.add_argument('--tree', required=True)
    job = jobs.add_parser('stamp')
    for name in ('--dist', '--version', '--commit', '--built'):
        job.add_argument(name, required=True)
    args = parser.parse_args()
    if args.job == 'stamp':
        for top, ending in ((WINDOWS, '.zip'), (LINUX, '.tar.gz')):
            stamp(os.path.join(args.dist, top + ending), top, args.version, args.commit, args.built)
        return
    try:
        run = find(args.repo, code_here(args.tree))
    except (OSError, subprocess.SubprocessError, ValueError, KeyError, TypeError) as error:
        say(f'Could not look for a finished build: {error!r}')
        run = None
    if run:
        say(f'Using the packages of {run["html_url"]} (commit {run["head_sha"]}): the same code, built and tested.')
    else:
        say('No finished build of this code: building it now.')
    print(f'run={run["id"] if run else ""}')
    print(f'built={run["head_sha"] if run else ""}')


if __name__ == '__main__':
    main()
