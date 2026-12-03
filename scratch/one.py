import pathlib
import sys

ROOT = pathlib.Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "port/tools"))
import ps3

for name in sys.argv[1:]:
    source = ROOT / name
    out, error = ps3.compile_one(source)
    print(out)
    if error:
        print(error[:6000])
        raise SystemExit(1)
print("ok")
