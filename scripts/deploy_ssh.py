import hashlib
import os
import posixpath
import shlex
import paramiko

LOCAL_DIST = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "dist", "PowerTuner"))
REMOTE_APP = "/mnt/SDCARD/Apps/PowerTuner"
APP_BIN_NAME = "powertuner"

SKIP_FILES = {"app.log", "app.log.old", "led_config.ini"}
SKIP_DIRS = {"logs"}


def require_env(name: str) -> str:
    val = os.environ.get(name, "").strip()
    if not val:
        raise RuntimeError(f"Missing required environment variable: {name}")
    return val


def run_ssh(client: paramiko.SSHClient, cmd: str, timeout: int = 30):
    _, out, err = client.exec_command(cmd, timeout=timeout)
    o = out.read().decode("utf-8", "replace")
    e = err.read().decode("utf-8", "replace")
    rc = out.channel.recv_exit_status()
    return rc, o, e


def sha256_file(path: str) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        while True:
            chunk = f.read(65536)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()


def upload_file_atomic(client: paramiko.SSHClient, local_path: str, remote_path: str):
    tmp_path = remote_path + ".tmp"
    q_tmp = shlex.quote(tmp_path)
    q_dst = shlex.quote(remote_path)
    stdin, out, err = client.exec_command(
        f"cat > {q_tmp} && mv -f {q_tmp} {q_dst}", timeout=180
    )
    with open(local_path, "rb") as f:
        while True:
            chunk = f.read(65536)
            if not chunk:
                break
            stdin.write(chunk)
    stdin.flush()
    stdin.channel.shutdown_write()
    rc = out.channel.recv_exit_status()
    if rc != 0:
        err_msg = err.read().decode("utf-8", "replace")
        run_ssh(client, f"rm -f {q_tmp}", timeout=10)
        raise RuntimeError(f"Failed uploading {remote_path}: {err_msg}")


def upload_dir(client: paramiko.SSHClient, local_dir: str, remote_dir: str):
    q_rdir = shlex.quote(remote_dir)
    prune_expr = " ".join(
        f"-path {shlex.quote(posixpath.join(remote_dir, d))} -prune -o"
        for d in sorted(SKIP_DIRS)
    )
    rc, listing, _ = run_ssh(
        client,
        f"mkdir -p {q_rdir} && find {q_rdir} -maxdepth 3 {prune_expr} "
        f"-type f -exec sha256sum {{}} + 2>/dev/null || true",
        timeout=20,
    )
    remote_hashes = {}
    if rc == 0:
        for line in listing.splitlines():
            parts = line.strip().split(None, 1)
            if len(parts) == 2:
                remote_hashes[parts[1]] = parts[0]

    for root, dirs, files in os.walk(local_dir):
        dirs[:] = [d for d in sorted(dirs) if d not in SKIP_DIRS]
        rel = os.path.relpath(root, local_dir)
        r_cur = remote_dir if rel == "." else posixpath.join(remote_dir, rel.replace("\\", "/"))
        mkdirs = [f"mkdir -p {shlex.quote(r_cur)}"] + [
            f"mkdir -p {shlex.quote(posixpath.join(r_cur, d))}" for d in dirs
        ]
        run_ssh(client, " && ".join(mkdirs), timeout=15)

        for fname in sorted(files):
            if rel == "." and fname in SKIP_FILES:
                continue
            lpath = os.path.join(root, fname)
            rpath = posixpath.join(r_cur, fname)
            if remote_hashes.get(rpath) == sha256_file(lpath):
                print(f"[skip] {rpath}")
                continue
            print(f"[put]  {rpath} ({os.path.getsize(lpath)} B)")
            upload_file_atomic(client, lpath, rpath)


def main():
    host = require_env("BRICK_HOST")
    user = require_env("BRICK_USER")
    password = require_env("BRICK_PASS")

    if not os.path.isdir(LOCAL_DIST):
        raise RuntimeError(f"Missing dist directory: {LOCAL_DIST}")

    client = paramiko.SSHClient()
    if os.environ.get("BRICK_ALLOW_NEW_HOST_KEY", "").strip() != "1":
        client.load_system_host_keys()
    client.set_missing_host_key_policy(paramiko.AutoAddPolicy())
    client.connect(host, username=user, password=password, timeout=15)

    upload_dir(client, LOCAL_DIST, REMOTE_APP)

    q_app = shlex.quote(REMOTE_APP)
    q_bin = shlex.quote(f"./{APP_BIN_NAME}")
    verify_cmd = (
        f"set -e; cd {q_app}; chmod +x {q_bin} ./launch.sh 2>/dev/null || true; "
        f"LD_LIBRARY_PATH=/usr/trimui/lib /lib/ld-linux-aarch64.so.1 --list {q_bin}"
    )
    rc, out, err = run_ssh(client, verify_cmd, timeout=20)
    print(out)
    if err:
        print("STDERR:", err)
    client.close()
    if rc != 0:
        raise RuntimeError(f"Dynamic link verification failed (rc={rc})")
    print("[ok] Deploy & dynamic link check passed!")


if __name__ == "__main__":
    main()
