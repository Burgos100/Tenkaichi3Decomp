import pathlib, sys, time
ROOT = pathlib.Path('/home/renzo/BT3Test/Tenkaichi3PS3')
sys.path.insert(0, str(ROOT / 'port/tools'))
import ps3
# Frontend target that honours __ptr32 (x86-64); the backend stays powerpc64.
ps3.TARGET = ["--target=x86_64-unknown-linux-gnu"]
t = time.time()
o, err = ps3.compile_one(ROOT / 'src/battle/btl_obj.c')
print('object:', o)
print('error:', err)
print('seconds:', round(time.time() - t, 1))
