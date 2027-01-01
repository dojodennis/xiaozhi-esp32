"""Install only the immutable public data needed by the native host suite."""
import argparse
import hashlib
import io
from pathlib import Path
from typing import NamedTuple
import urllib.request
import zipfile


class Package(NamedTuple):
    url: str
    archive_sha256: str
    members: tuple[tuple[str, str, str], ...]


BASE = "https://components-file.espressif.com/components/"
PACKAGES = (
    Package(
        BASE + "espressif/cjson/1.7.19~2/espressif__cjson-v1.7.19_2.zip",
        "2e13f18fa612d85eeec4001dee87b246beac64cf019bc28d4c4e2e1910adc7f1",
        (
            ("cJSON/cJSON.c", "espressif__cjson/cJSON/cJSON.c",
             "607e756460fa0de37d20a7a9181f2de29c97bfb7ce5a0e6c2f548243836cd852"),
            ("cJSON/cJSON.h", "espressif__cjson/cJSON/cJSON.h",
             "25b0145150d500498e4d209cec69c18c42cf818bffcc54690be3b895a2a16dee"),
        ),
    ),
    Package(
        BASE + "78/xiaozhi-fonts/2.0.0/78__xiaozhi-fonts-v2.0.0.zip",
        "c0037519e1a0d0145e7aed5bd26f399d88de175c8c6f018b5a8def136ecf5321",
        (("src/font_noto_sans_basic_30_4.c",
          "78__xiaozhi-fonts/src/font_noto_sans_basic_30_4.c",
          "175e91f910a0034c83eb8353397e47ccfdfd3f7f0b28e40f0c989cc47770cc24"),),
    ),
)
MAX_ARCHIVE_BYTES = 8 * 1024 * 1024
MAX_MEMBER_BYTES = 2 * 1024 * 1024


def digest(data):
    return hashlib.sha256(data).hexdigest()


class NoRedirect(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, *args, **kwargs):
        raise RuntimeError("unexpected host-input download redirect")


def download(url):
    if url not in {package.url for package in PACKAGES}:
        raise ValueError("unapproved host-input URL")
    opener = urllib.request.build_opener(urllib.request.ProxyHandler({}), NoRedirect())
    with opener.open(url, timeout=30) as response:
        data = response.read(MAX_ARCHIVE_BYTES + 1)
    if len(data) > MAX_ARCHIVE_BYTES:
        raise ValueError("host-input archive exceeds bound")
    return data


def prepare(root, packages=PACKAGES, fetch=download):
    managed = (Path(root).resolve() / "managed_components")
    pending = []
    for package in packages:
        needed = []
        for member, relative, expected in package.members:
            destination = managed / relative
            if not destination.resolve().is_relative_to(managed):
                raise ValueError("host-input path leaves managed directory")
            if destination.exists():
                if digest(destination.read_bytes()) != expected:
                    raise ValueError(f"existing host input differs: {relative}")
            else:
                needed.append((member, destination, expected))
        if not needed:
            continue
        data = fetch(package.url)
        if len(data) > MAX_ARCHIVE_BYTES or digest(data) != package.archive_sha256:
            raise ValueError("host-input archive identity mismatch")
        with zipfile.ZipFile(io.BytesIO(data)) as archive:
            for member, destination, expected in needed:
                if archive.getinfo(member).file_size > MAX_MEMBER_BYTES:
                    raise ValueError("host-input member exceeds bound")
                raw = archive.read(member)
                if digest(raw) != expected:
                    raise ValueError("host-input member identity mismatch")
                pending.append((destination, raw))
    # Verify every archive/member before writing any missing input.
    for destination, raw in pending:
        destination.parent.mkdir(parents=True, exist_ok=True)
        destination.write_bytes(raw)
    return [
        (relative, expected)
        for package in packages for _, relative, expected in package.members
    ]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, default=Path(__file__).resolve().parents[1])
    args = parser.parse_args()
    for relative, expected in prepare(args.root):
        print(f"{expected}  managed_components/{relative}")


if __name__ == "__main__":
    main()
