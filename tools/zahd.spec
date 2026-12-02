# PyInstaller spec: the HD texture pack maker (tools/za/hd_pack.py) as a standalone onedir helper, so the start screen
# (Files > HD textures, runtime/ui/launcher.mm) can scale the game's textures from the player's own game files without
# Python. -> build/helper/zahd/ (zahd[.exe] + _internal/ with ooz and hd_native), built by tools/za/dist.sh, which
# puts Real-ESRGAN (ncnn Vulkan, BSD-3-Clause) and texconv (DirectXTex, MIT) in zahd/tools/. Same command line as
# hd_pack.py.
import os
import sys

TOOLS = os.path.normpath(SPECPATH)
ROOT = os.path.dirname(TOOLS)
LIB = 'dll' if sys.platform == 'win32' else 'so'
OOZ = os.path.join(ROOT, 'build', 'ooz', 'ooz.dll' if sys.platform == 'win32' else 'libooz.so')
NATIVE = os.path.join(ROOT, 'build', 'hdnative', 'hd_native.' + LIB)

a = Analysis(
    [os.path.join(TOOLS, 'za', 'hd_pack.py')],
    pathex=[os.path.join(TOOLS, 'za')],
    binaries=[(OOZ, '.'), (NATIVE, '.')],  # (_internal/: hd_pack.py looks there, sys._MEIPASS)
    excludes=['tkinter', 'pydoc', 'doctest', 'unittest', 'pdb', 'IPython', 'setuptools', '_distutils_hack',
              'pkg_resources', 'ssl', '_ssl', '_hashlib'],
    noarchive=False,
)
pyz = PYZ(a.pure)
exe = EXE(
    pyz,
    a.scripts,
    exclude_binaries=True,
    name='zahd',
    console=True,  # (its lines go to textures/hd.log; no window: CREATE_NO_WINDOW)
    strip=sys.platform == 'darwin',
    upx=False,
)
coll = COLLECT(exe, a.binaries, a.datas, strip=sys.platform == 'darwin', upx=False, name='zahd')
