"""Extract verified portable Python archives and wheels."""
from pathlib import Path
import shutil
import stat
import zipfile


def extract(archive, destination, wheel=False):
    destination = destination.resolve()
    with zipfile.ZipFile(archive) as files:
        for member in files.infolist():
            if member.is_dir():
                continue
            if stat.S_ISLNK(member.external_attr >> 16):
                raise RuntimeError("Archive contains an unsupported symbolic link")
            parts = Path(member.filename).parts
            if wheel and len(parts) > 2 and parts[0].endswith(".data"):
                if parts[1] not in ("purelib", "platlib"):
                    continue
                parts = parts[2:]
            path = (destination / Path(*parts)).resolve()
            if not path.is_relative_to(destination):
                raise RuntimeError("Archive member escapes portable runtime")
            path.parent.mkdir(parents=True, exist_ok=True)
            with files.open(member) as source, path.open("wb") as target:
                shutil.copyfileobj(source, target)
