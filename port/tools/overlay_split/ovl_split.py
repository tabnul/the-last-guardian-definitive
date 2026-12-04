import re
P = 'f:/development/HayatoG-tlg_pc/wt-hygiene/port/gpu/shim/tlg_overlay.cpp'
s = open(P, encoding='utf-8').read()
at = s.index
anon_a = at('namespace {\n\nstd::mutex imgui_mutex')
anon_b = at('} // namespace\n\nvoid Init(')
img = at('// tlg: graphics presets (TlgSettings::GraphicsPresetNames)')
tabs = at('void PerformanceTab() {')
mk = at('void MakeMoveIcons() {')
fun = s.rindex('\n\n', 0, mk) + 2
rc = at('int RestartChanges() {')
tro = at('// tlg: Trophies tab and unlock pop-up')
menu = at('void Menu() {')
sva = at('// ---- Save dialogs: drawing.')
ld = at('void LoadingScreen() {')
svb = at('// imgui_mutex held. The backend frees a texture')
sm = at('int64_t SteadyMs() {')
svc = at('void BeginSaveList(')
ste = at('void SetTextEntry(')
CHUNKS = {'image': [(img, tabs)], 'tabs': [(tabs, fun)], 'fun': [(fun, rc)], 'trophies': [(tro, menu)],
          'save': [(sva, ld), (svb, sm), (svc, ste)]}


def cut_main():
    out, p = [], 0
    for a, b in sorted(r for v in CHUNKS.values() for r in v):
        out.append(s[p:a])
        p = b
    out.append(s[p:])
    return ''.join(out)


def text(name):
    return cut_main() if name == 'main' else ''.join(s[a:b] for a, b in CHUNKS[name])


def strip(t):
    t = re.sub(r'//[^\n]*', '', t)
    return re.sub(r'"(?:[^"\\\n]|\\.)*"', '""', t)


if __name__ == '__main__':
    defs = {}
    for name in ['main'] + list(CHUNKS):
        t = text(name)
        if name == 'main':
            t = t[t.index('namespace {\n\nstd::mutex'):t.index('} // namespace\n\nvoid Init(')]
        for ln in strip(t).split('\n'):
            if not ln or ln[0] in ' \t}#/' or re.match(r'\s*\d', ln):
                continue
            m = re.match(r'(?:template\s*<[^>]*>\s*)?(?:struct|using|enum)\s+(\w+)', ln)
            if m:
                defs.setdefault(m.group(1), name)
                continue
            m = re.match(r'[^=({;]*?\b(\w+)\s*\(', ln)
            if m and not ln.rstrip().endswith(';'):
                defs.setdefault(m.group(1), name)
                continue
            head = re.split(r'[={]', ln)[0] if '(' not in ln.split('=')[0] else ln
            for d in re.finditer(r'(\w+)\s*(?:\[[^\]]*\])?\s*(?:=|\{|;|,|$)', head):
                defs.setdefault(d.group(1), name)
    uses = {}
    for name in ['main'] + list(CHUNKS):
        toks = set(re.findall(r'\b\w+\b', strip(text(name))))
        for k, owner in defs.items():
            if owner != name and k in toks:
                uses.setdefault(k, [owner, set()])[1].add(name)
    out = {}
    for k, (o, u) in uses.items():
        out.setdefault((o, tuple(sorted(u))), []).append(k)
    for (o, u), ks in sorted(out.items()):
        print(o, '->', ','.join(u), ':', ' '.join(ks))
