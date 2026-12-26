"""Builds a clean release folder from an allow-list. Local only: nothing is uploaded.

python -P scripts/package_release.py [--build DIR] [--out DIR]
Only the files listed below are copied. The script then checks the result and fails (and removes it) if
anything else is there, a needed file or DLL is missing, or personal data is found.
"""
import argparse, fnmatch, getpass, os, shutil, struct, subprocess, sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
DEPS = REPO / 'deps'
NAME = 'PathOfNeoRemastered'
MARKER = '.pon_release_draft'
# from the build folder
BUILD_FILES = [NAME + '.exe', 'pon_shaders.manifest', 'dxcompiler.dll', 'dxil.dll',
    'amd_fidelityfx_loader_dx12.dll', 'amd_fidelityfx_upscaler_dx12.dll', 'amd_fidelityfx_framegeneration_dx12.dll',
    'sl.interposer.dll', 'sl.common.dll', 'sl.dlss.dll', 'sl.dlss_g.dll', 'sl.reflex.dll', 'sl.pcl.dll',
    'nvngx_dlss.dll', 'nvngx_dlssg.dll']
COMPILER_FILES = ['clang.exe', 'lld-link.exe', 'xbe_recomp.exe', NAME + '.lib', 'LLVM-LICENSE.txt', 'config/game.toml']
CRT = ['msvcp140.dll', 'msvcp140_2.dll', 'msvcp140_atomic_wait.dll', 'vcruntime140.dll', 'vcruntime140_1.dll']


def compiler_tree(build):
    """(source, relative path) of the text files the first start compiles with, taken from the repository."""
    out = [(f, 'compiler/include/cpu/' + f.name) for f in (REPO / 'game/sdk/runtime/cpu').glob('x86_*.h')]
    out += [(f, 'compiler/include/freestanding/' + f.name) for f in (REPO / 'game/sdk/runtime/cpu/freestanding').iterdir() if f.is_file()]
    out += [(f, f'compiler/xdk/{f.parent.name}/layout.toml') for f in (REPO / 'game/sdk/xdk').glob('*/layout.toml')]
    return out


def crt_dir():
    base = Path(os.environ.get('ProgramFiles(x86)', r'C:\Program Files (x86)')) / 'Microsoft Visual Studio/2022/BuildTools/VC/Redist/MSVC'
    found = sorted(base.glob('14.*/x64/Microsoft.VC*.CRT'))
    if not found:
        sys.exit('Visual C++ redistributable folder not found under ' + str(base))
    return found[-1]


def notices(build):
    parts = [('Recompiler and runtime (XboxXBE-Recomp)', REPO / 'game/sdk/LICENSE'),
             ('toml++, Dear ImGui, SDL, DirectX Shader Compiler', REPO / 'game/sdk/THIRD_PARTY.txt'),
             ('Zydis', build / '_deps/zydis-src/LICENSE'),
             ('dxil.dll (Microsoft)', build / '_deps/dxc-src/LICENSE-MS.txt'),
             ('DirectX Shader Compiler (MIT parts)', build / '_deps/dxc-src/LICENSE-MIT.txt'),
             ('clang and lld (LLVM)', build / 'compiler/LLVM-LICENSE.txt'),
             ('NVIDIA Streamline', DEPS / 'streamline/license.txt'),
             ('NVIDIA DLSS (nvngx_*.dll)', DEPS / 'streamline/bin/x64/nvngx_dlss.license.txt'),
             ('NVIDIA Reflex', DEPS / 'streamline/bin/x64/reflex.license.txt'),
             ('AMD FidelityFX SDK (FSR)', DEPS / 'fidelityfx/Kits/FidelityFX/docs/license.md')]
    parts += [(f.stem.replace('OFL_', '') + ' font', f) for f in sorted((REPO / 'game/src/launcher/fonts').glob('OFL_*.txt'))]
    text = 'THIRD PARTY SOFTWARE AND FONTS\n\nMicrosoft Visual C++ runtime DLLs are redistributed under the Visual Studio licence terms.\n'
    for title, path in parts:
        if not path.is_file():
            sys.exit(f'licence file missing: {path}')
        text += f"\n\n{'=' * 78}\n{title}\n{'=' * 78}\n\n" + path.read_text(encoding='utf-8', errors='replace')
    return text


def imports(path):
    """Names in a PE file's import table (delay loads not included)."""
    d = path.read_bytes()
    pe = struct.unpack_from('<I', d, 0x3C)[0]
    nsec, optsize = struct.unpack_from('<H', d, pe + 6)[0], struct.unpack_from('<H', d, pe + 20)[0]
    opt = pe + 24
    rva = struct.unpack_from('<I', d, opt + 112 + 8)[0]
    secs = [struct.unpack_from('<IIII', d, opt + optsize + 40 * i + 8) for i in range(nsec)]

    def off(r):
        for vsize, va, rsize, raw in secs:
            if va <= r < va + max(vsize, rsize):
                return r - va + raw
        raise ValueError(f'{path}: bad address')
    names, at = [], off(rva) if rva else None
    while at is not None:
        n = struct.unpack_from('<I', d, at + 12)[0]
        if not n:
            break
        o = off(n)
        names.append(d[o:d.index(0, o)].decode().lower())
        at += 20
    return names


def check(root, allowed):
    bad = []
    have = {p.relative_to(root).as_posix() for p in root.rglob('*') if p.is_file()}
    bad += [f'not on the allow-list: {f}' for f in sorted(have - allowed)]
    bad += [f'missing: {f}' for f in sorted(allowed - have)]
    # game content, translated code, personal files: never, whatever the list says
    for f in have:
        low = f.lower()
        if any(fnmatch.fnmatch(low, p) for p in ('*.iso', '*.xiso', '*.xbe', '*.xpr', '*.xvu', '*.dfu', '*.sfd', '*.mp4', '*.mp3', '*.wav', '*.flac', '*.ogg', '*.dmp',
                '*.log', '*.pdb', '*.obj', '*.cpp', 'settings*.toml', '*game_path.txt', '*gpu_caps.txt', '*_built.txt',
                '*recipes.bin', '*pso_manifest.bin', NAME.lower() + '.dll')):
            bad.append(f'forbidden file type: {f}')
    # personal data: this PC's account name and profile paths, as ASCII or UTF-16
    words = {getpass.getuser(), '\\Users\\' + getpass.getuser(), str(Path.home())}
    needles = [w.lower().encode(e) for w in words if len(w) > 3 for e in ('utf-8', 'utf-16-le')]
    # this PC's build folders (a pdb path, __FILE__ text, a comment)
    local = [w.lower().encode(e) for w in (str(REPO), REPO.as_posix()) for e in ('utf-8', 'utf-16-le')]
    for f in sorted(have):
        data = (root / f).read_bytes().lower()
        if any(n in data for n in local):
            bad.append(f'local build path in {f}')
        if any(n in data for n in needles):
            bad.append(f'personal data (account name or profile path) in {f}')
    # every imported DLL is in the folder beside the program or part of Windows
    system = Path(os.environ['SystemRoot']) / 'System32'
    for f in sorted(have):
        if not f.lower().endswith(('.exe', '.dll')):
            continue
        folder = (root / f).parent
        for dll in imports(root / f):
            if dll.startswith('api-ms-') or dll == NAME.lower() + '.dll' or dll == NAME.lower() + '.exe':
                continue
            if (folder / dll).is_file():
                continue
            if dll.startswith(('msvcp', 'vcruntime', 'concrt')) or not (system / dll).is_file():
                bad.append(f'{f} imports {dll}, which is not in the release')
    return bad


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--build', type=Path, default=REPO / 'game/out/build/release')
    ap.add_argument('--out', type=Path, default=REPO / 'dist')
    a = ap.parse_args()
    build, out = a.build.resolve(), a.out.resolve()
    if out.exists() and any(out.iterdir()) and not (out / MARKER).is_file():
        sys.exit(f'{out} is not empty and was not made by this script: left alone')
    root = out / NAME
    if root.exists():
        shutil.rmtree(root)  # (the script never makes links in here)
    root.mkdir(parents=True)
    (out / MARKER).write_text('made by scripts/package_release.py\n')

    plan = [(build / f, f) for f in BUILD_FILES]
    plan += [(build / 'compiler' / f, 'compiler/' + f) for f in COMPILER_FILES]
    plan += compiler_tree(build)
    crt = crt_dir()
    plan += [(crt / f, f) for f in CRT]
    plan += [(crt / f, 'compiler/' + f) for f in ('msvcp140.dll', 'vcruntime140.dll', 'vcruntime140_1.dll')]
    # NO MUSIC: the four files in the build's custom_music\ are tagged as commercial soundtrack recordings (research/release_checklist.md)
    plan += [(REPO / 'release/README.txt', 'README.txt')]
    # the launcher's pictures (still frames from the game's own renderer; the player's own "Make previews" ones win over them)
    pics = sorted((REPO / 'release/launcher_pics').glob('pv_*'))
    if len(pics) < 50:
        sys.exit('release/launcher_pics is missing or incomplete')
    plan += [(f, 'launcher_pics/' + f.name) for f in pics]
    missing = [str(s) for s, _ in plan if not s.is_file()]
    if missing:
        sys.exit('missing sources:\n  ' + '\n  '.join(missing))
    for src, rel in plan:
        (root / rel).parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(src, root / rel)
    (root / 'THIRD_PARTY_NOTICES.txt').write_text(notices(build), encoding='utf-8')
    (root / 'assets').mkdir()  # empty: the player's disc image goes here

    bad = check(root, {rel for _, rel in plan} | {'THIRD_PARTY_NOTICES.txt'})
    if bad:
        shutil.rmtree(root)
        sys.exit('RELEASE FAILED\n  ' + '\n  '.join(bad))
    files = [p for p in root.rglob('*') if p.is_file()]
    print(f'OK: {len(files)} files, {sum(p.stat().st_size for p in files) / 2**20:.0f} MB in {root}')


if __name__ == '__main__':
    main()
