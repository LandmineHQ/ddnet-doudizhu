"""Tests for `container-entrypoint.sh`.

The entrypoint is the only part of the volume handling that runs inside the
container, so it is exercised as a real shell script instead of being mirrored in
Python. The tests copy the script next to a stub `DDNet-Server`, point it at a
temporary template and data directory, and assert what it did to that directory.

A POSIX `sh` is required. On a machine without one (a Windows checkout, for
example) the tests are skipped instead of silently passing: the CI Linux job
still runs them, and a local run reports the skip.
"""

import os
import pathlib
import shutil
import subprocess
import tempfile
import unittest

SCRIPT = pathlib.Path(__file__).resolve().parent / "container-entrypoint.sh"

# The stub stands in for the server binary; the entrypoint only `exec`s it. It
# reports `HOME` as well, because the entrypoint has to hand the run user its own
# home directory when it drops privileges.
SERVER_STUB = """#!/bin/sh
printf 'server: %s\\n' "$*"
printf 'server home: %s\\n' "$HOME"
"""


def find_shell() -> str | None:
    """Return a POSIX shell that can run the script, or None."""
    for candidate in ("/bin/sh", "sh", r"C:\Program Files\Git\bin\sh.exe"):
        path = shutil.which(candidate) if not candidate.startswith("C:") else candidate
        if path and pathlib.Path(path).exists():
            probe = subprocess.run(
                [path, "-c", "echo ok"], capture_output=True, text=True, check=False
            )
            if probe.returncode == 0 and probe.stdout.strip() == "ok":
                return path
    return None


class EntrypointTest(unittest.TestCase):
    shell: str | None = None

    @classmethod
    def setUpClass(cls) -> None:
        cls.shell = find_shell()

    def setUp(self) -> None:
        if self.shell is None:
            self.skipTest("no POSIX sh available")
        self._tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self._tmp.cleanup)
        self.root = pathlib.Path(self._tmp.name)
        self.template = self.root / "template"
        self.data = self.root / "data"
        self.run_dir = self.root / "run"
        self.home = self.root / "home"
        self.home.mkdir()
        self.run_dir.mkdir()
        (self.template / "maps").mkdir(parents=True)
        (self.template / "maps7").mkdir()
        (self.template / "mapres").mkdir()
        self.write(self.template / "autoexec_server.cfg", b"sv_name Template\n")
        self.write(self.template / "wordlist.txt", b"word\n" * 1100)
        self.write(self.template / "censorlist.txt", b"")
        self.write(self.template / "announcement.txt", b"")
        self.write(self.template / "maps" / "doudizhu.map", b"map data")
        self.write(self.template / "maps7" / "readme.txt", b"seven")
        shutil.copy(SCRIPT, self.run_dir / "entrypoint.sh")
        stub = self.run_dir / "DDNet-Server"
        self.write(stub, SERVER_STUB.encode())
        stub.chmod(0o755)
        self.symlinks_work = self.probe_symlinks()

    def probe_symlinks(self) -> bool:
        """True when `ln -s` makes a real symlink, not a copy.

        MSYS/Git Bash on Windows without symlink support emulates `ln -s` by
        copying a directory. The entrypoint detects that case and keeps the old
        layout, so the link-specific tests only mean something where the host
        can create real links (the Linux CI job is one).
        """
        probe = self.root / "symlink-probe"
        target = self.root / "symlink-target"
        target.mkdir()
        result = subprocess.run(
            [self.shell, "-c", f'ln -s "{target}" "{probe}" && test -L "{probe}"'],
            capture_output=True,
            text=True,
            check=False,
        )
        return result.returncode == 0

    def require_symlinks(self) -> None:
        if not self.symlinks_work:
            self.skipTest("this shell cannot create real symbolic links")

    @staticmethod
    def write(path: pathlib.Path, payload: bytes) -> None:
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(payload)

    def run_entrypoint(
        self,
        *args: str,
        path_prefix: pathlib.Path | None = None,
        env_extra: dict[str, str] | None = None,
    ) -> subprocess.CompletedProcess[str]:
        environment = dict(os.environ)
        environment["DOUDIZHU_TEMPLATE_DIR"] = str(self.template)
        environment["DOUDIZHU_DATA_DIR"] = str(self.data)
        # The entrypoint links `$HOME/.local/share/ddnet` to the data volume, so
        # tests must never inherit the developer's real home directory.
        environment["HOME"] = str(self.home)
        if path_prefix is not None:
            environment["PATH"] = os.pathsep.join(
                [str(path_prefix), environment.get("PATH", "")]
            )
        if env_extra:
            environment.update(env_extra)
        return subprocess.run(
            [self.shell, "entrypoint.sh", *args],
            cwd=self.run_dir,
            capture_output=True,
            text=True,
            env=environment,
            check=False,
        )

    def data_file(self, name: str) -> bytes:
        return (self.data / name).read_bytes()

    def test_first_start_restores_every_template_entry(self) -> None:
        result = self.run_entrypoint()
        self.assertEqual(result.returncode, 0, result.stderr)
        for name in (
            "autoexec_server.cfg",
            "wordlist.txt",
            "censorlist.txt",
            "announcement.txt",
            "maps/doudizhu.map",
            "maps7/readme.txt",
        ):
            self.assertEqual(
                (self.data / name).read_bytes(),
                (self.template / name).read_bytes(),
                name,
            )
        self.assertTrue((self.data / "mapres").is_dir())
        self.assertEqual(list((self.data / "mapres").iterdir()), [])

    def test_existing_files_are_never_overwritten(self) -> None:
        self.write(self.data / "autoexec_server.cfg", b"sv_name Mine\n")
        self.write(self.data / "maps" / "doudizhu.map", b"my map")
        result = self.run_entrypoint()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.data_file("autoexec_server.cfg"), b"sv_name Mine\n")
        self.assertEqual(self.data_file("maps/doudizhu.map"), b"my map")
        # A file that was missing is still restored.
        self.assertEqual(
            self.data_file("wordlist.txt"), (self.template / "wordlist.txt").read_bytes()
        )

    def test_deleted_file_is_restored_on_restart(self) -> None:
        self.assertEqual(self.run_entrypoint().returncode, 0)
        (self.data / "maps" / "doudizhu.map").unlink()
        (self.data / "wordlist.txt").unlink()
        result = self.run_entrypoint()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(
            self.data_file("maps/doudizhu.map"), (self.template / "maps" / "doudizhu.map").read_bytes()
        )
        self.assertEqual(
            self.data_file("wordlist.txt"), (self.template / "wordlist.txt").read_bytes()
        )

    def test_new_template_entry_reaches_an_existing_data_dir(self) -> None:
        self.write(self.data / "autoexec_server.cfg", b"sv_name Mine\n")
        self.write(self.template / "maps" / "extra.map", b"extra")
        result = self.run_entrypoint()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.data_file("maps/extra.map"), b"extra")
        self.assertEqual(self.data_file("autoexec_server.cfg"), b"sv_name Mine\n")

    def test_files_that_only_exist_in_the_data_dir_are_kept(self) -> None:
        self.write(self.data / "maps" / "custom.map", b"custom")
        result = self.run_entrypoint()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.data_file("maps/custom.map"), b"custom")

    def test_empty_mapres_marker_is_created_again(self) -> None:
        self.assertEqual(self.run_entrypoint().returncode, 0)
        (self.data / "mapres").rmdir()
        result = self.run_entrypoint()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue((self.data / "mapres").is_dir())

    def test_directory_where_a_template_file_belongs_stops_the_start(self) -> None:
        (self.data / "wordlist.txt").mkdir(parents=True)
        result = self.run_entrypoint()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("not a regular file", result.stderr)
        self.assertNotIn("server:", result.stdout)

    def test_symlink_where_a_template_file_belongs_stops_the_start(self) -> None:
        (self.data / "maps").mkdir(parents=True)
        (self.data / "maps" / "doudizhu.map").symlink_to(self.root / "elsewhere")
        result = self.run_entrypoint()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("not a regular file", result.stderr)

    def test_file_where_a_template_directory_belongs_stops_the_start(self) -> None:
        self.data.mkdir()
        self.write(self.data / "maps", b"not a directory")
        result = self.run_entrypoint()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("not a directory", result.stderr)

    def test_missing_template_stops_the_start(self) -> None:
        shutil.rmtree(self.template)
        result = self.run_entrypoint()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("template is missing", result.stderr)

    def test_nested_template_directories_are_created_parent_first(self) -> None:
        self.write(self.template / "maps" / "auto" / "deep.map", b"deep")
        result = self.run_entrypoint()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.data_file("maps/auto/deep.map"), b"deep")
        self.assertTrue((self.data / "maps" / "auto").is_dir())

    def test_unreadable_data_directory_stops_the_start(self) -> None:
        self.data.mkdir()
        if os.name == "nt":
            self.skipTest("POSIX permissions are not enforced the same way on Windows")
        self.data.chmod(0o555)
        self.addCleanup(self.data.chmod, 0o755)
        result = self.run_entrypoint()
        self.assertNotEqual(result.returncode, 0)
        self.assertNotIn("server:", result.stdout)

    def test_arguments_reach_the_server(self) -> None:
        result = self.run_entrypoint("-f", "custom.cfg")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("server: -f custom.cfg", result.stdout)

    def test_sqlite_database_lives_in_the_volume_behind_a_link(self) -> None:
        self.require_symlinks()
        result = self.run_entrypoint()
        self.assertEqual(result.returncode, 0, result.stderr)
        link = self.home / ".local/share/ddnet"
        self.assertTrue(link.is_symlink())
        self.assertEqual(link.resolve(), self.data.resolve())
        # Writing the default sv_sqlite_file path lands in the named volume.
        self.write(link / "ddnet-server.sqlite", b"volume-db")
        self.assertEqual(self.data_file("ddnet-server.sqlite"), b"volume-db")

    def test_legacy_database_files_move_into_the_volume(self) -> None:
        self.require_symlinks()
        legacy = self.home / ".local/share/ddnet"
        legacy.mkdir(parents=True)
        self.write(legacy / "ddnet-server.sqlite", b"legacy-db")
        self.write(legacy / "ddnet-server.sqlite-wal", b"legacy-wal")
        self.write(legacy / "ddnet-server.sqlite-shm", b"legacy-shm")
        result = self.run_entrypoint()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.data_file("ddnet-server.sqlite"), b"legacy-db")
        self.assertEqual(self.data_file("ddnet-server.sqlite-wal"), b"legacy-wal")
        self.assertEqual(self.data_file("ddnet-server.sqlite-shm"), b"legacy-shm")
        self.assertTrue(legacy.is_symlink())
        self.assertEqual(legacy.resolve(), self.data.resolve())
        self.assertIn("moved", result.stdout)

    def test_an_existing_volume_database_is_not_overwritten(self) -> None:
        self.require_symlinks()
        self.data.mkdir(parents=True)
        self.write(self.data / "ddnet-server.sqlite", b"volume-db")
        legacy = self.home / ".local/share/ddnet"
        legacy.mkdir(parents=True)
        self.write(legacy / "ddnet-server.sqlite", b"legacy-db")
        result = self.run_entrypoint()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.data_file("ddnet-server.sqlite"), b"volume-db")
        self.assertIn("kept existing", result.stdout)
        self.assertEqual(self.data_file("ddnet-server.sqlite.legacy"), b"legacy-db")
        self.assertTrue(legacy.is_symlink())
        self.assertEqual(legacy.resolve(), self.data.resolve())

    def test_the_database_link_is_idempotent(self) -> None:
        self.require_symlinks()
        self.assertEqual(self.run_entrypoint().returncode, 0)
        second = self.run_entrypoint()
        self.assertEqual(second.returncode, 0, second.stderr)
        link = self.home / ".local/share/ddnet"
        self.assertTrue(link.is_symlink())
        self.assertEqual(link.resolve(), self.data.resolve())
        self.assertNotIn("moved", second.stdout)

    def test_a_legacy_directory_with_other_files_stops_the_start(self) -> None:
        self.require_symlinks()
        legacy = self.home / ".local/share/ddnet"
        legacy.mkdir(parents=True)
        self.write(legacy / "notes.txt", b"keep me")
        result = self.run_entrypoint()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("cannot move into the volume", result.stderr)
        self.assertFalse(legacy.is_symlink())

    def test_the_root_branch_hands_the_server_the_run_users_home(self) -> None:
        """The image starts the entrypoint as root, so this branch has to work.

        `setpriv` changes the identity but keeps the environment, so a server
        started from a root entrypoint would keep `HOME=/root` and fail to create
        its user directory. The fakes on `PATH` run the root branch as an
        ordinary user: `id` reports 0, `chown` does nothing, `getent` answers with
        the temporary home directory. Git's `sh` on Windows puts its own tools
        ahead of `PATH`, so this case only runs where that does not happen. The
        image smoke test in `ci.yml` covers the same property with a real
        `setpriv` and a real volume.
        """
        home = self.home
        self.assertTrue(home.is_dir())
        bin_dir = self.write_fakes(home)
        result = self.run_entrypoint(path_prefix=bin_dir, env_extra={"HOME": "/root"})
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn(f"server home: {home}", result.stdout)
        self.assertNotIn("server home: /root", result.stdout)

    def test_an_unknown_run_user_home_stops_the_start(self) -> None:
        bin_dir = self.write_fakes(None)
        result = self.run_entrypoint(path_prefix=bin_dir)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("cannot determine the home directory", result.stderr)
        self.assertNotIn("server:", result.stdout)

    def write_fakes(self, home: pathlib.Path | None) -> pathlib.Path:
        """Write a `bin` directory that makes the root branch runnable here."""
        bin_dir = self.root / "fake-bin"
        bin_dir.mkdir(exist_ok=True)
        # The script only asks `id -u`, and only to learn whether it is root.
        self.write(bin_dir / "id", b"#!/bin/sh\nprintf '0\\n'\n")
        self.write(bin_dir / "chown", b"#!/bin/sh\nexit 0\n")
        # `setpriv` is replaced by a shim that drops the options it is given and
        # runs the rest, which is exactly what the script asks of it.
        self.write(
            bin_dir / "setpriv",
            b"#!/bin/sh\n"
            b'while [ "$#" -gt 0 ]; do\n'
            b'\tcase "$1" in\n'
            b"\t--reuid|--regid) shift 2 ;;\n"
            b"\t--init-groups) shift ;;\n"
            b"\t*) break ;;\n"
            b"\tesac\n"
            b"done\n"
            b'exec "$@"\n',
        )
        self.write(
            bin_dir / "fake-home.txt",
            b"" if home is None else str(home).encode() + b"\n",
        )
        self.write(
            bin_dir / "getent",
            b"#!/bin/sh\n"
            b'dir=$(dirname "$0")\n'
            b'home=$(cat "$dir/fake-home.txt")\n'
            b'[ -n "$home" ] || exit 2\n'
            b"printf 'ddnet:x:10001:10001::%s:/bin/sh\\n' \"$home\"\n",
        )
        for name in ("id", "chown", "setpriv", "getent"):
            (bin_dir / name).chmod(0o755)
        self.require_honoured_path(bin_dir)
        return bin_dir

    def require_honoured_path(self, bin_dir: pathlib.Path) -> None:
        """Skip when `PATH` is not enough to shadow the system tool.

        Linux `sh` searches `PATH` in order, so the fakes win. Git's `sh` on
        Windows reorders it, so the cases that need the root branch are reported
        as skipped there instead of failing for the wrong reason. The Linux CI job
        runs them, and the image smoke test checks the same property end to end.
        """
        probe = subprocess.run(
            [self.shell, "-c", "command -v id"],
            capture_output=True,
            text=True,
            env={**os.environ, "PATH": f"{bin_dir}{os.pathsep}{os.environ.get('PATH', '')}"},
            check=False,
        )
        resolved = (probe.stdout or "").strip()
        if "fake-bin" not in resolved:
            self.skipTest(f"this shell does not search the given PATH first ({resolved or 'none'})")


if __name__ == "__main__":
    unittest.main()
