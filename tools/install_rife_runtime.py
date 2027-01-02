"""Pinned per-user installer. Invoked by the PowerShell bootstrap, never pip."""
import argparse
from datetime import datetime, timezone
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import time
import traceback
import urllib.request
import uuid

sys.dont_write_bytecode = True
sys.stdout.reconfigure(encoding="utf-8", errors="backslashreplace")
sys.stderr.reconfigure(encoding="utf-8", errors="backslashreplace")
PACKAGE = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(PACKAGE / "tools"))
sys.path.insert(0, str(PACKAGE / "python/rife"))
from runtime_lease import RuntimeBusy, RuntimeLease
import prepare_rife_runtime as setup

EXIT = {"ready": 0, "missing": 10, "repair": 11, "unsupported": 12, "busy": 13, "error": 1}
REQUIRED_FREE = 14_000_000_000
INSTALLED_BYTES = 7_900_000_000
RENAME_DELAYS = (0.25, 0.5, 1.0, 2.0, 2.0, 2.0)


import rife_install_common as common
from rife_install_common import (normalized, sha, log, lock_owners, rename_runtime,
                                 rename_diagnostics, transaction_path, write_transaction,
                                 recover_transaction, download, install_overlay)


def health(stage, package, output):
    command = [str(stage / "python/python.exe"), "-I", "-B", str(package / "python/rife/check_runtime.py"),
               "--root", str(stage), "--package", str(package), "--result", str(output)]
    environment = {k: v for k, v in os.environ.items() if k.upper() in ("SYSTEMROOT", "WINDIR", "TEMP", "TMP", "LOCALAPPDATA")}
    environment["PATH"] = str(stage / "python") + os.pathsep + str(stage / "python/Lib/site-packages/torch/lib") + os.pathsep + str(Path(os.environ["SystemRoot"]) / "System32")
    started = time.monotonic()
    log("Validator starting: executable=" + command[0] + " cwd=" + str(stage))
    completed = subprocess.run(command, env=environment, cwd=stage, capture_output=True, text=True,
                               timeout=115, creationflags=subprocess.CREATE_NO_WINDOW)
    log("Validator process exited: code=" + str(completed.returncode) +
        " elapsed_s=" + format(time.monotonic() - started, ".3f"))
    if completed.stdout.strip():
        log(completed.stdout.strip())
    if completed.stderr.strip():
        log(completed.stderr.strip())
    if not output.is_file():
        raise RuntimeError("RIFE validation produced no result")
    result = json.loads(output.read_text(encoding="utf-8-sig"))
    if completed.returncode != 0 or result["status"] != "ready":
        raise RuntimeError(result.get("message", "RIFE validation failed"))
    return result


def install(root, cache, crt_source, package=PACKAGE, skip_tensorrt=False, reinstall=False):
    root = root.absolute()
    parent = root.parent
    parent.mkdir(parents=True, exist_ok=True)
    if root.is_symlink() or (root.exists() and root.lstat().st_file_attributes & 0x400):
        raise RuntimeError("The managed RIFE destination must be a regular directory, not a junction")
    with RuntimeLease(root, exclusive=True):
        recover_transaction(root)
        engine_cache = root.parent.parent / "RIFECache"
        if reinstall:
            if root.parent.name != "RIFE" or root.parent.parent.name != "ofxr-bridge":
                raise RuntimeError("Clean reinstall is restricted to the managed OFXR RIFE directory")
            if engine_cache.exists() and (engine_cache.is_symlink() or engine_cache.lstat().st_file_attributes & 0x400):
                raise RuntimeError("Clean reinstall refuses a linked TensorRT cache")
        if shutil.disk_usage(parent).free < REQUIRED_FREE:
            raise RuntimeError("RIFE needs at least 14 GB of free space for downloads and staged installation")
        lock_path = package / "python/rife/runtime-lock.json"
        lock = json.loads(lock_path.read_text())
        stage = parent / ("." + root.name + ".stage-" + uuid.uuid4().hex)
        previous = parent / ("." + root.name + ".previous-" + uuid.uuid4().hex)
        stage.mkdir()
        promoted = False
        recovery_failed = False
        try:
            log("Installing pinned Python, PyTorch and RIFE models")
            for asset in lock["assets"]:
                archive = download(asset, cache)
                if asset["path"].startswith("models/"):
                    target = stage / asset["path"]
                    target.parent.mkdir(parents=True, exist_ok=True)
                    shutil.copy2(archive, target)
                elif archive.suffix == ".whl":
                    setup.extract(archive, stage / "python/Lib/site-packages", wheel=True)
                elif archive.suffix == ".zip":
                    setup.extract(archive, stage / "python")
                else:
                    raise RuntimeError("Unsupported core dependency format")
            for item in lock["msvc_crt"]["files"]:
                original = crt_source / item["name"]
                if not original.is_file() or sha(original) != item["sha256"]:
                    raise RuntimeError("Missing or incorrect bundled portable CRT: " + item["name"])
                shutil.copy2(original, stage / "python" / item["name"])
            (stage / "python/python312._pth").write_text("python312.zip\n.\nLib/site-packages\n../app\nimport site\n", encoding="utf-8")
            if not skip_tensorrt:
                log("Installing pinned TensorRT backend")
                backend = lock["tensorrt_backend"]
                destination = stage / "backends/tensorrt"
                for asset in backend["assets"]:
                    archive = download(asset, cache)
                    if asset.get("format") == "tensorrt-wrapper-sdist":
                        setup.extract_tensorrt_wrapper(archive, destination)
                    else:
                        setup.extract(archive, destination, wheel=True)
                (destination / "ofxr-backend.json").write_text(json.dumps(backend, indent=2), encoding="utf-8")
            log("Applying the complete OFXR overlay shipped with this release")
            overlay = install_overlay(stage, package, lock, cache)
            receipt = {"schema": 1, "lock_sha256": hashlib.sha256(normalized(lock_path)).hexdigest(),
                       "overlay_sha256": overlay, "base_commit": lock["model_source"]["commit"],
                       "installed_utc": datetime.now(timezone.utc).isoformat(), "backend": "nvidia"}
            (stage / "install-receipt.json").write_text(json.dumps(receipt, indent=2), encoding="utf-8")
            (stage / "runtime.json").write_bytes(normalized(lock_path))
            log("Checking imports, pinned versions and actual small NVIDIA CUDA inference")
            result = health(stage, package, parent / "stage-health.json")
            write_transaction(root, stage, previous, "prepared")
            try:
                if root.exists():
                    rename_runtime(root, previous, "move-previous-runtime")
                rename_runtime(stage, root, "activate-validated-runtime")
                promoted = True
                write_transaction(root, stage, previous, "committed")
            except BaseException as error:
                try:
                    recover_transaction(root)
                except Exception as recovery_error:
                    recovery_failed = True
                    error.add_note("RIFE recovery also failed: " + repr(recovery_error))
                    log("Recovery failed; runtime directories and journal preserved:\n" + traceback.format_exc())
                promoted = False
                raise
            if previous.exists():
                assert previous.resolve().is_relative_to(parent.resolve())
                try:
                    shutil.rmtree(previous)
                except OSError:
                    log("The new runtime is ready; previous runtime cleanup is deferred: " + str(previous))
            if not previous.exists():
                transaction_path(root).unlink(missing_ok=True)
            if reinstall and engine_cache.exists():
                # Exact managed sibling only; games/ and logs/ remain outside
                # the replaced runtime. An active worker cannot hold this lease.
                if engine_cache.resolve().parent != root.parent.parent.resolve():
                    raise RuntimeError("TensorRT cache escapes the managed OFXR directory")
                shutil.rmtree(engine_cache)
                log("Previous TensorRT engines removed; recorded games preserved")
            result.update(root=str(root), installed_bytes=sum(p.stat().st_size for p in root.rglob("*") if p.is_file()))
            log("RIFE installation complete: " + str(root))
            return result
        finally:
            if not promoted and stage.exists() and not recovery_failed:
                assert stage.resolve().is_relative_to(parent.resolve())
                active_error = sys.exc_info()[0] is not None
                try:
                    shutil.rmtree(stage)
                except OSError:
                    log("Staging cleanup failed; directory retained: " + str(stage) + "\n" + traceback.format_exc())
                    if not active_error:
                        raise


def main():
    global LOG
    parser = argparse.ArgumentParser()
    parser.add_argument("--root", type=Path, required=True)
    parser.add_argument("--cache", type=Path, required=True)
    parser.add_argument("--crt-source", type=Path, required=True)
    parser.add_argument("--result", type=Path, required=True)
    parser.add_argument("--skip-tensorrt", action="store_true")
    parser.add_argument("--reinstall", action="store_true")
    parser.add_argument("--backend", choices=("nvidia", "vulkan"), default="nvidia")
    args = parser.parse_args()
    logs = args.root.parent / "logs"
    logs.mkdir(parents=True, exist_ok=True)
    LOG = logs / ("install-" + datetime.now().strftime("%Y%m%d-%H%M%S") + "-" + str(os.getpid()) + ".log")
    common.LOG = LOG
    log("Installer rename-retry-v1; pid=" + str(os.getpid()) + " executable=" + str(sys.executable))
    result = {"schema": 1, "status": "error", "message": "", "root": str(args.root), "backend": "",
              "installed_bytes": INSTALLED_BYTES, "required_free_bytes": REQUIRED_FREE, "log_path": str(LOG)}
    if args.backend == "vulkan":
        result.update(backend="AMD Radeon / Vulkan (experimental)", installed_bytes=0, required_free_bytes=2_000_000_000)
    try:
        if args.backend == "vulkan":
            from install_rife_vulkan import install as install_vulkan
            result.update(install_vulkan(args.root, args.cache, args.crt_source))
        else:
            result.update(install(args.root, args.cache, args.crt_source, skip_tensorrt=args.skip_tensorrt, reinstall=args.reinstall))
    except RuntimeBusy as error:
        result.update(status="busy", message=str(error))
    except Exception as error:
        result.update(status="error", message="RIFE installation failed: " + str(error))
        log(result["message"])
        log(traceback.format_exc())
    result["log_path"] = str(LOG)
    args.result.parent.mkdir(parents=True, exist_ok=True)
    args.result.write_text(json.dumps(result, ensure_ascii=False), encoding="utf-8")
    return EXIT[result["status"]]


if __name__ == "__main__":
    if len(sys.argv) == 4 and sys.argv[1] == "--diagnose-locks":
        lock_owners(sys.argv[2], sys.argv[3])
    else:
        raise SystemExit(main())
