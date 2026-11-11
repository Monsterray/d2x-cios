"""Build the fatcheck test disk images (MBR, exFAT partition 0, FAT32 partition 1).

    python tests/wii/fatcheck/mkimages.py OUTDIR [LABEL...]     (default: A B)

Writes OUTDIR/disk-LABEL.img and OUTDIR/manifest-LABEL.txt (path, size, CRC32).
Needs Docker (in WSL on Windows), clang or cc, and Python 3.9+. See mkimg.sh.
"""
import pathlib
import shutil
import subprocess
import sys
import tempfile

HERE = pathlib.Path(__file__).resolve().parent
FATFS = HERE.parents[2] / "source" / "fat-module"


def sh(*cmd, **kw):
    print("+", " ".join(str(c) for c in cmd), flush=True)
    subprocess.run([str(c) for c in cmd], check=True, **kw)


def wsl_path(p):
    """The path as the Docker daemon sees it (WSL's /mnt/c/... on Windows)."""
    p = pathlib.Path(p).resolve()
    if sys.platform != "win32":
        return str(p)
    out = subprocess.run(["wsl", "-e", "wslpath", "-u", str(p).replace("\\", "/")],
                         check=True, capture_output=True, text=True)
    return out.stdout.strip()


def docker(*args):
    cmd = ["docker", "run", "--rm", *args]
    if sys.platform == "win32":
        cmd = ["wsl", "-e"] + cmd
    sh(*cmd, env=None)


def build_populate(tmp):
    conf = tmp / "conf"
    conf.mkdir()
    text = (FATFS / "ffconf.h").read_text()
    text = text.replace("#define FF_LFN_UNICODE\t0", "#define FF_LFN_UNICODE\t2")
    assert "FF_LFN_UNICODE\t2" in text
    (conf / "ffconf.h").write_text(text)
    exe = tmp / ("populate.exe" if sys.platform == "win32" else "populate")
    cc = shutil.which("clang") or shutil.which("cc") or "gcc"
    sh(cc, "-O1", "-w", "-I", conf, "-I", FATFS, HERE / "populate.c", FATFS / "ff.c",
       FATFS / "ffunicode.c", "-o", exe)
    return exe


def main():
    out = pathlib.Path(sys.argv[1]).resolve()
    labels = sys.argv[2:] or ["A", "B"]
    out.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory() as t:
        tmp = pathlib.Path(t)
        pop = build_populate(tmp)
        for label in labels:
            stage = tmp / ("stage-" + label)
            stage.mkdir()
            manifest = out / ("manifest-%s.txt" % label)
            sh(sys.executable, HERE / "mkfiles.py", stage, label, manifest)
            mounts = ["-v", "%s:/work:ro" % wsl_path(HERE), "-v", "%s:/out" % wsl_path(out),
                      "-v", "%s:/stage:ro" % wsl_path(stage)]
            docker(*mounts, "debian:trixie-slim", "sh", "/work/mkimg.sh", label, "format")
            sh(pop, out / ("ex-%s.img" % label), stage, manifest)
            docker(*mounts, "debian:trixie-slim", "sh", "/work/mkimg.sh", label, "assemble")


if __name__ == "__main__":
    main()
