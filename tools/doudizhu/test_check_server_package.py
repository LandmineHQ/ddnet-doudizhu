"""Tests for `check_server_package.py`.

The archives here are synthesized in a temporary directory, so the tests run
without a build and without the multi-megabyte real data tree. Each case changes
one property of a minimal valid package, which is what makes a failure point at
the rule that caught it.
"""

import pathlib
import tarfile
import tempfile
import unittest
import zipfile

try:
    from . import check_server_package
except ImportError:  # pragma: no cover - import style depends on the caller
    import sys

    sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
    import check_server_package

TOP = "DDNet-20.3-win64"
SERVER_EXE = f"{TOP}/DDNet-Server.exe"


def _base_files() -> dict[str, bytes]:
    """A minimal archive that satisfies every rule."""
    return {
        f"{TOP}/DDNet-Server.exe": b"MZ server",
        f"{TOP}/license.txt": b"license",
        f"{TOP}/storage.cfg": b"add_path $USERDIR\n",
        f"{TOP}/libcurl.dll": b"MZ dll",
        f"{TOP}/config_directory.bat": b"@echo off\r\n",
        f"{TOP}/data/announcement.txt": b"",
        f"{TOP}/data/autoexec_server.cfg": b"sv_gametype doudizhu\n",
        f"{TOP}/data/censorlist.txt": b"",
        f"{TOP}/data/doudizhu_ai.bin": b"DDZNN01\x00",
        f"{TOP}/data/wordlist.txt": b"word\n" * 1100,
        f"{TOP}/data/maps/doudizhu.map": b"map data",
        f"{TOP}/data/maps7/doudizhu.map": b"map data",
        f"{TOP}/data/mapres/": b"",
        f"{TOP}/data/maps/": b"",
        f"{TOP}/data/maps7/": b"",
    }


def _write_zip(path: pathlib.Path, files: dict[str, bytes]) -> None:
    with zipfile.ZipFile(path, "w", zipfile.ZIP_DEFLATED) as archive:
        for name, payload in files.items():
            archive.writestr(name, payload)


def _write_tar_xz(path: pathlib.Path, files: dict[str, bytes]) -> None:
    with tarfile.open(path, "w:xz") as archive:
        for name, payload in files.items():
            info = tarfile.TarInfo(name.rstrip("/"))
            if name.endswith("/"):
                info.type = tarfile.DIRTYPE
                info.mode = 0o755
                archive.addfile(info)
                continue
            info.size = len(payload)
            import io

            archive.addfile(info, io.BytesIO(payload))


class ServerPackageTest(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self._tmp.cleanup)
        self.directory = pathlib.Path(self._tmp.name)

    def _check_zip(self, files: dict[str, bytes]) -> list[str]:
        path = self.directory / "package.zip"
        _write_zip(path, files)
        return check_server_package.check(path)

    def _check_tar(self, files: dict[str, bytes]) -> list[str]:
        path = self.directory / "package.tar.xz"
        _write_tar_xz(path, files)
        return check_server_package.check(path)

    def test_minimal_package_passes(self) -> None:
        self.assertEqual(self._check_zip(_base_files()), [])
        self.assertEqual(self._check_tar(_base_files()), [])

    def test_missing_map_fails(self) -> None:
        files = _base_files()
        del files[f"{TOP}/data/maps/doudizhu.map"]
        self.assertTrue(any("doudizhu.map" in problem for problem in self._check_zip(files)))

    def test_missing_mapres_marker_fails(self) -> None:
        files = _base_files()
        for name in (f"{TOP}/data/mapres/",):
            del files[name]
        problems = self._check_zip(files)
        self.assertTrue(any("data/mapres/" in problem for problem in problems))

    def test_mapres_with_images_fails(self) -> None:
        files = _base_files()
        files[f"{TOP}/data/mapres/game.png"] = b"\x89PNG"
        problems = self._check_zip(files)
        self.assertTrue(any("must stay empty" in problem for problem in problems))

    def test_skins_fail(self) -> None:
        files = _base_files()
        files[f"{TOP}/data/skins/ddz1_heart_a.png"] = b"\x89PNG"
        problems = self._check_zip(files)
        self.assertTrue(any("data/skins/" in problem for problem in problems))

    def test_client_fonts_fail(self) -> None:
        files = _base_files()
        files[f"{TOP}/data/fonts/DejaVuSans.ttf"] = b"font"
        problems = self._check_zip(files)
        self.assertTrue(any("data/fonts/" in problem for problem in problems))

    def test_client_audio_fails(self) -> None:
        files = _base_files()
        files[f"{TOP}/data/audio/beep.wv"] = b"audio"
        problems = self._check_zip(files)
        self.assertTrue(any("data/audio/" in problem for problem in problems))

    def test_client_sprite_fails(self) -> None:
        files = _base_files()
        files[f"{TOP}/data/game.png"] = b"\x89PNG"
        problems = self._check_zip(files)
        self.assertTrue(any("client sprite" in problem for problem in problems))

    def test_client_executable_fails(self) -> None:
        files = _base_files()
        files[f"{TOP}/DDNet.exe"] = b"MZ client"
        problems = self._check_zip(files)
        self.assertTrue(any("client executable" in problem for problem in problems))

    def test_two_top_level_directories_fail(self) -> None:
        files = _base_files()
        files["DDNet-20.3-win64-extra/readme.txt"] = b"extra"
        with self.assertRaises(check_server_package.CheckError):
            self._check_zip(files)

    def test_missing_wordlist_fails(self) -> None:
        files = _base_files()
        del files[f"{TOP}/data/wordlist.txt"]
        problems = self._check_zip(files)
        self.assertTrue(any("wordlist.txt" in problem for problem in problems))

    def test_missing_ai_model_fails(self) -> None:
        files = _base_files()
        del files[f"{TOP}/data/doudizhu_ai.bin"]
        problems = self._check_zip(files)
        self.assertTrue(any("doudizhu_ai.bin" in problem for problem in problems))

    def test_missing_maps7_fails(self) -> None:
        files = _base_files()
        del files[f"{TOP}/data/maps7/"]
        problems = self._check_zip(files)
        self.assertTrue(any("data/maps7/" in problem for problem in problems))

    def test_unsafe_member_fails(self) -> None:
        files = _base_files()
        files[f"{TOP}/../outside.txt"] = b"escape"
        problems = self._check_zip(files)
        self.assertTrue(any("unsafe" in problem for problem in problems))

    def test_empty_archive_fails(self) -> None:
        with self.assertRaises(check_server_package.CheckError):
            self._check_zip({})

    def test_unknown_extension_fails(self) -> None:
        path = self.directory / "package.7z"
        path.write_bytes(b"not an archive")
        with self.assertRaises(check_server_package.CheckError):
            check_server_package.check(path)

    def test_linux_package_passes(self) -> None:
        files = {
            "DDNet-20.3-linux_x86_64/DDNet-Server": b"\x7fELF server",
            "DDNet-20.3-linux_x86_64/license.txt": b"license",
            "DDNet-20.3-linux_x86_64/storage.cfg": b"add_path $USERDIR\n",
            "DDNet-20.3-linux_x86_64/config_directory.sh": b"#!/bin/sh\n",
            "DDNet-20.3-linux_x86_64/data/announcement.txt": b"",
            "DDNet-20.3-linux_x86_64/data/autoexec_server.cfg": b"sv_gametype doudizhu\n",
            "DDNet-20.3-linux_x86_64/data/censorlist.txt": b"",
            "DDNet-20.3-linux_x86_64/data/doudizhu_ai.bin": b"DDZNN01\x00",
            "DDNet-20.3-linux_x86_64/data/wordlist.txt": b"word\n" * 1100,
            "DDNet-20.3-linux_x86_64/data/maps/doudizhu.map": b"map data",
            "DDNet-20.3-linux_x86_64/data/maps7/doudizhu.map": b"map data",
            "DDNet-20.3-linux_x86_64/data/mapres/": b"",
            "DDNet-20.3-linux_x86_64/data/maps/": b"",
            "DDNet-20.3-linux_x86_64/data/maps7/": b"",
        }
        self.assertEqual(self._check_tar(files), [])


if __name__ == "__main__":
    unittest.main()
