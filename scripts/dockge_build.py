import json
import os
import shutil
import stat
import zipfile

LOCAL_ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
DEFAULT_NAS_SHARE = r"\\TRUENAS\AgentsShare\PowerTunerBrick"


def sync_to_nas(nas_share: str = DEFAULT_NAS_SHARE):
    os.makedirs(nas_share, exist_ok=True)
    for stale in ("build_status.json", "build.log"):
        p = os.path.join(nas_share, stale)
        if os.path.exists(p):
            os.remove(p)

    for fname in ("Makefile", "docker-build.sh"):
        src = os.path.join(LOCAL_ROOT, fname)
        dst = os.path.join(nas_share, fname)
        with open(src, "rb") as f:
            data = f.read().replace(b"\r\n", b"\n")
        with open(dst, "wb") as f:
            f.write(data)

    src_dir = os.path.join(LOCAL_ROOT, "src")
    dst_src = os.path.join(nas_share, "src")
    os.makedirs(dst_src, exist_ok=True)
    for fname in os.listdir(src_dir):
        s = os.path.join(src_dir, fname)
        d = os.path.join(dst_src, fname)
        if os.path.isfile(s):
            with open(s, "rb") as f:
                data = f.read().replace(b"\r\n", b"\n")
            with open(d, "wb") as f:
                f.write(data)

    pkg_dir = os.path.join(LOCAL_ROOT, "pkg")
    dst_pkg = os.path.join(nas_share, "pkg")
    os.makedirs(dst_pkg, exist_ok=True)
    for fname in os.listdir(pkg_dir):
        s = os.path.join(pkg_dir, fname)
        d = os.path.join(dst_pkg, fname)
        if not os.path.isfile(s):
            continue
        if fname.endswith((".sh", ".json", ".ini", ".conf")):
            with open(s, "rb") as f:
                data = f.read().replace(b"\r\n", b"\n")
            with open(d, "wb") as f:
                f.write(data)
        else:
            shutil.copy2(s, d)
    print(f"[sync] Synced PowerTunerBrick to {nas_share}")


def package_local_dist(nas_share: str = DEFAULT_NAS_SHARE):
    nas_dist = os.path.join(nas_share, "dist", "PowerTuner")
    local_dist_root = os.path.join(LOCAL_ROOT, "dist")
    local_dist = os.path.join(local_dist_root, "PowerTuner")
    if not os.path.isdir(nas_dist):
        raise RuntimeError(f"Missing NAS dist output: {nas_dist}")

    if os.path.exists(local_dist):
        shutil.rmtree(local_dist)
    os.makedirs(local_dist_root, exist_ok=True)
    shutil.copytree(nas_dist, local_dist)

    zip_path = os.path.join(local_dist_root, "PowerTuner.zip")
    if os.path.exists(zip_path):
        os.remove(zip_path)

    exec_names = {"powertuner", "launch.sh"}
    with zipfile.ZipFile(zip_path, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=9) as zf:
        for root, dirs, files in os.walk(local_dist):
            for dname in sorted(dirs):
                full_d = os.path.join(root, dname)
                arc_d = os.path.relpath(full_d, local_dist_root).replace("\\", "/") + "/"
                zi = zipfile.ZipInfo(arc_d)
                zi.external_attr = (stat.S_IFDIR | 0o755) << 16
                zf.writestr(zi, b"")
            for fname in sorted(files):
                full_f = os.path.join(root, fname)
                arc_f = os.path.relpath(full_f, local_dist_root).replace("\\", "/")
                zi = zipfile.ZipInfo(arc_f)
                zi.compress_type = zipfile.ZIP_DEFLATED
                mode = 0o755 if fname in exec_names else 0o644
                zi.external_attr = (stat.S_IFREG | mode) << 16
                with open(full_f, "rb") as f:
                    zf.writestr(zi, f.read())

    print(f"[dist] Copied to {local_dist} and created {zip_path} ({os.path.getsize(zip_path)} B)")


if __name__ == "__main__":
    import sys
    nas_share = os.environ.get("NAS_SHARE", DEFAULT_NAS_SHARE)
    if len(sys.argv) > 1 and sys.argv[1] == "package":
        package_local_dist(nas_share)
    else:
        sync_to_nas(nas_share)
