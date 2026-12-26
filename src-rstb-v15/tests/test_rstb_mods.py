"""Grow a synthetic resource size table (o2n/rstb.h) the way the RomFS mods
layer does, and read the stored .zs back with the vendored zstd decoder."""
from pathlib import Path
import os
import shutil
import subprocess
import tempfile
import unittest

ROOT=Path(__file__).resolve().parents[1]
ZSTD=ROOT/'third_party/zstd/lib'


@unittest.skipUnless(shutil.which('cc'), 'host C compiler required')
class RstbMods(unittest.TestCase):
    def test_grow_store_and_sarc(self):
        with tempfile.TemporaryDirectory() as directory:
            binary=Path(directory)/'rstb_mods'
            sources=[str(p) for p in sorted((ZSTD/'common').glob('*.c'))]
            sources+=[str(p) for p in sorted((ZSTD/'decompress').glob('*.c'))]
            subprocess.run(['cc','-O1','-g','-fsanitize=address,undefined','-fno-omit-frame-pointer',
                            '-DZSTD_DISABLE_ASM','-I',str(ROOT/'include'),'-I',str(ZSTD),
                            str(ROOT/'tests/rstb_mods.c'),str(ROOT/'src/common/rstb.c'),
                            *sources,'-o',str(binary)],check=True)
            env=dict(os.environ,ASAN_OPTIONS='detect_leaks=0')
            result=subprocess.run([str(binary)],capture_output=True,text=True,env=env)
            self.assertEqual(result.returncode,0,result.stdout+result.stderr)
            self.assertIn('rstb_mods passed',result.stdout)


if __name__=='__main__':unittest.main()
