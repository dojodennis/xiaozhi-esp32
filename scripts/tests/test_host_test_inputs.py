"""Host-input preparation pins content and fails before writing bad inputs."""
import hashlib
import importlib.util
import io
from pathlib import Path
import tempfile
import unittest
import zipfile

SPEC = importlib.util.spec_from_file_location(
    "host_inputs", Path(__file__).resolve().parents[1] / "prepare_host_test_inputs.py")
inputs = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(inputs)


def fixture():
    stream = io.BytesIO()
    with zipfile.ZipFile(stream, "w") as archive:
        archive.writestr("source.c", b"public fixture\n")
    data = stream.getvalue()
    package = inputs.Package("synthetic", inputs.digest(data), (
        ("source.c", "fixture/source.c", inputs.digest(b"public fixture\n")),))
    return data, package


class HostInputTests(unittest.TestCase):
    def test_install_and_verified_cache_need_no_second_fetch(self):
        data, package = fixture()
        with tempfile.TemporaryDirectory() as root:
            inputs.prepare(root, (package,), lambda _: data)
            path = Path(root) / "managed_components/fixture/source.c"
            self.assertEqual(path.read_bytes(), b"public fixture\n")
            inputs.prepare(root, (package,), lambda _: self.fail("verified cache fetched"))

    def test_wrong_archive_is_rejected_before_writes(self):
        _, package = fixture()
        with tempfile.TemporaryDirectory() as root:
            with self.assertRaisesRegex(ValueError, "archive identity"):
                inputs.prepare(root, (package,), lambda _: b"changed archive")
            self.assertFalse((Path(root) / "managed_components").exists())

    def test_wrong_member_is_rejected_before_writes(self):
        data, package = fixture()
        package = package._replace(members=(("source.c", "fixture/source.c", "0" * 64),))
        with tempfile.TemporaryDirectory() as root:
            with self.assertRaisesRegex(ValueError, "member identity"):
                inputs.prepare(root, (package,), lambda _: data)
            self.assertFalse((Path(root) / "managed_components").exists())

    def test_changed_cache_is_preserved_and_rejected(self):
        _, package = fixture()
        with tempfile.TemporaryDirectory() as root:
            path = Path(root) / "managed_components/fixture/source.c"
            path.parent.mkdir(parents=True)
            path.write_bytes(b"retained mismatch")
            with self.assertRaisesRegex(ValueError, "existing host input differs"):
                inputs.prepare(root, (package,), lambda _: self.fail("unexpected download"))
            self.assertEqual(path.read_bytes(), b"retained mismatch")

    def test_path_escape_is_rejected(self):
        _, package = fixture()
        package = package._replace(members=(("source.c", "../escape.c", "0" * 64),))
        with tempfile.TemporaryDirectory() as root:
            with self.assertRaisesRegex(ValueError, "leaves managed"):
                inputs.prepare(root, (package,), lambda _: self.fail("unexpected download"))
