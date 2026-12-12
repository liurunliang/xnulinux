#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Build the Linux-hosted x86_64 Mach-O toolchain (mig, cctools/ld64, MacOSX26.1 SDK, KDK headers)
for compiling xnu-12377.121.6 (ARCH_CONFIGS=X86_64) natively on x86_64 Linux.

Expects scripts/x86-xnu-fetch.py to have already downloaded and verified the pinned inputs.
Runs completely offline / sandboxed.
"""
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import zipfile

ROOT = Path(__file__).resolve().parents[1]
DVM = ROOT / "build/dvm"
LOCK = json.loads((DVM / "configs/env.lock.json").read_text())
TC_LOCK = json.loads((DVM / "compat/xnu-linux/linux/sources.json").read_text())
JOBS = int(os.environ.get("JOBS", str(os.cpu_count() or 8)))


def _detect_llvm_bin() -> Path:
    req = ("clang", "clang++", "llvm-config")
    env_bin = os.environ.get("LLVM_BIN")
    if env_bin:
        cand = Path(env_bin)
        if all((cand / t).is_file() for t in req):
            return cand
        raise SystemExit(f"x86-xnu-build-toolchain: LLVM_BIN={env_bin} is missing {', '.join(req)}")
    for ver in (19, 20, 21, 18):
        cand = Path(f"/usr/lib/llvm-{ver}/bin")
        if all((cand / t).is_file() for t in req):
            return cand
    clang_path = shutil.which("clang")
    if clang_path:
        cand = Path(clang_path).resolve().parent
        if all((cand / t).is_file() for t in req):
            return cand
    raise SystemExit("x86-xnu-build-toolchain: missing LLVM toolchain (install llvm-19 clang-19 lld-19 or set LLVM_BIN)")


LLVM_BIN = _detect_llvm_bin()


def sha256(path: Path) -> str:
    with path.open("rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest()


def run(argv, cwd=None, log=None, env=None):
    argv = [str(x) for x in argv]
    if log:
        print(f"+ ({log.name}) {' '.join(argv)}", flush=True)
        with log.open("w") as stream:
            subprocess.run(argv, cwd=cwd, env=env, stdout=stream, stderr=subprocess.STDOUT, check=True)
    else:
        print("+", " ".join(argv), flush=True)
        subprocess.run(argv, cwd=cwd, env=env, check=True)


def extract_sdk() -> Path:
    sdk_dir = DVM / "toolchains/sdks"
    sdk = sdk_dir / "MacOSX26.1.sdk"
    if not (sdk / "SDKSettings.json").exists():
        archive = DVM / LOCK["downloads"]["macosx-sdk"]["to"]
        if not archive.exists():
            raise SystemExit(f"Missing {archive}; run scripts/x86-xnu-fetch.py first")
        run(["tar", "-C", sdk_dir, "-xf", archive])
    return sdk


def build_mig_and_cctools(out: Path, logs: Path) -> Path:
    prefix = out / "toolchain"
    sources = DVM / "toolchains/linux-sources"

    if not (prefix / "bin/mig").exists() or not (prefix / "bin/migcom").exists():
        work = out / "mig-work"
        if not work.exists():
            run(["git", "clone", "--no-hardlinks", sources / "bootstrap_cmds-linux", work])
        run(["autoreconf", "--install"], cwd=work, log=logs / "mig-autoreconf.log")
        run(["./configure", f"--prefix={prefix}"], cwd=work, log=logs / "mig-configure.log")
        run(["make", f"-j{JOBS}"], cwd=work, log=logs / "mig-build.log")
        run(["make", "install"], cwd=work, log=logs / "mig-install.log")
    else:
        print("cached: mig + migcom", flush=True)

    if not (prefix / "bin/x86_64-apple-darwin-ld").exists():
        work = out / "cctools-work"
        if not work.exists():
            run(["git", "clone", "--no-hardlinks", sources / "cctools-port-linux", work])
        cdir = work / "cctools"
        run([
            "./configure",
            f"--prefix={prefix}",
            "--target=x86_64-apple-darwin",
            "--disable-tapi-support",
            f"--with-llvm-config={LLVM_BIN / 'llvm-config'}",
            f"CC={LLVM_BIN / 'clang'}",
            f"CXX={LLVM_BIN / 'clang++'}",
        ], cwd=cdir, log=logs / "cctools-configure.log")
        run(["make", f"-j{JOBS}"], cwd=cdir, log=logs / "cctools-build.log")
        run(["make", "install"], cwd=cdir, log=logs / "cctools-install.log")
    else:
        print("cached: cctools-port (x86_64-apple-darwin-ld)", flush=True)

    return prefix


def install_adapters(out: Path, prefix: Path, sdk: Path):
    python_deps = out / "python-deps"
    wheel = DVM / "toolchains/linux/openstep_parser-2.0.3-py3-none-any.whl"
    if not (python_deps / "openstep_parser").exists():
        with zipfile.ZipFile(wheel) as zf:
            zf.extractall(python_deps)

    # Create a macosx-aware darwin-tool.py based on DroidVM's adapter.
    src_adapter = (DVM / "compat/xnu-linux/linux/darwin-tool.py").read_text()
    patched = src_adapter.replace(
        'if sdk not in ("iphoneos", config["sdk"]):',
        'if sdk not in ("macosx", "iphoneos", config["sdk"]):',
    )
    adapter = out / "darwin-tool-x86.py"
    adapter.write_text(patched)
    adapter.chmod(0o755)

    binpath = out / "bin"
    binpath.mkdir(parents=True, exist_ok=True)
    for name in ("xcrun", "target-clang", "target-clang++", "plutil", "ditto"):
        link = binpath / name
        link.unlink(missing_ok=True)
        link.symlink_to(adapter)

    tools = {
        "clang": str(binpath / "target-clang"),
        "clang++": str(binpath / "target-clang++"),
        "mig": str(prefix / "bin/mig"),
        "migcom": str(prefix / "bin/migcom"),
        "dsymutil": str(LLVM_BIN / "dsymutil"),
    }
    for name in ("ar", "nm", "lipo", "libtool", "otool", "strip", "nmedit", "ld"):
        tools[name] = str(prefix / "bin" / f"x86_64-apple-darwin-{name}")
    for name in ("git", "cmake", "ninja", "unifdef", "python3"):
        val = shutil.which(name)
        if not val:
            raise SystemExit(f"Missing host tool: {name}")
        tools[name] = val

    settings = json.loads((sdk / "SDKSettings.json").read_text())
    config = {
        "sdk": str(sdk),
        "sdk_version": settings["Version"],
        "clang": str(LLVM_BIN / "clang"),
        "clangxx": str(LLVM_BIN / "clang++"),
        "ld": str(prefix / "bin/x86_64-apple-darwin-ld"),
        "tools": tools,
        "python_deps": str(python_deps),
        "native_compile": True,
        "drop_args": [
            "-mno-implicit-sme",
            "-mllvm",
            "-aarch64-enable-sink-fold=true",
        ],
        "sdk_settings_sha256": sha256(sdk / "SDKSettings.json"),
    }
    (binpath / "linux-toolchain.json").write_text(json.dumps(config, indent=2) + "\n")
    print(f"x86_64 Darwin toolchain adapters ready: {binpath}", flush=True)


def extract_kdk():
    xdir = DVM / "out/x12377"
    kdk_out = xdir / "kdk"
    stamp = kdk_out / ".lock"
    record = json.dumps(
        {k: LOCK["downloads"][k]["sha256"] for k in ("kdk", "kdk-headers.py")},
        sort_keys=True,
    )
    if stamp.exists() and stamp.read_text() == record:
        print("cached: KDK headers", flush=True)
        return
    script = DVM / LOCK["downloads"]["kdk-headers.py"]["to"]
    dmg = DVM / LOCK["downloads"]["kdk"]["to"]
    tmp = xdir / "build/tmp"
    tmp.mkdir(parents=True, exist_ok=True)
    env = dict(os.environ, TMPDIR=str(tmp))
    run([sys.executable, script, "--dmg", dmg, "--sha256", LOCK["downloads"]["kdk"]["sha256"], kdk_out], env=env)
    stamp.write_text(record)


def main():
    out = DVM / "toolchains/linux-x86"
    logs = out / "logs"
    logs.mkdir(parents=True, exist_ok=True)

    sdk = extract_sdk()
    prefix = build_mig_and_cctools(out, logs)
    install_adapters(out, prefix, sdk)
    extract_kdk()
    print("x86_64 XNU-12377 build toolchain ready!", flush=True)


if __name__ == "__main__":
    main()
