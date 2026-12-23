#!/usr/bin/env python3
import importlib.util
import tempfile
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location("package_mwrt_installer", ROOT / "scripts/package-mwrt-installer.py")
module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(module)


with tempfile.TemporaryDirectory() as td:
    root = Path(td)
    flat = root / "S25u60-5g"
    flat.write_bytes(b"../init.d/u60-5g\r\n")
    assert module.flattened_overlay_symlink_target("etc/rc.d/S25u60-5g", flat) == "../init.d/u60-5g"

    bad = root / "S25u60-5g.bad"
    bad.write_bytes(b"../init.d/u60-modemd\n")
    assert module.flattened_overlay_symlink_target("etc/rc.d/S25u60-5g", bad) is None

    real = root / "S25u60-5g.real"
    real.symlink_to("../init.d/u60-5g")
    assert module.flattened_overlay_symlink_target("etc/rc.d/S25u60-5g", real) is None

print("installer symlink recovery cases passed")
