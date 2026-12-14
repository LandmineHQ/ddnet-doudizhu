# -*- coding: utf-8 -*-
"""Guards the ci job graph: the container image must not wait for Windows.

The two platform builds are separate jobs rather than one matrix job, because
GitHub only reports a matrix job as finished after every variant has completed.
A single matrix job therefore made the image job wait for the Windows build even
though the image is assembled from the Linux package alone. These tests fail if a
future edit merges the jobs back or re-adds the Windows dependency.

The workflow is YAML, but only a flat, regular subset of it is read here: a job id
at two-space indent, its `name`/`runs-on`/`needs`/`strategy` keys at four, and
step names at six. Scanning that subset by indentation keeps the test on the
standard library alone, like every other Python test in this repository: the
Windows runner does not ship PyYAML, so importing it would fail one platform and
pass the other. A job the scanner cannot classify fails the tests instead of
being skipped, which is what keeps the simplification honest.
"""
import re
import unittest
from pathlib import Path

CI_PATH = Path(__file__).resolve().parents[2] / ".github" / "workflows" / "ci.yml"


def _as_needs(value):
    """Normalizes the three spellings of `needs` to a list of job ids."""
    value = value.strip()
    if value.startswith("[") and value.endswith("]"):
        return [item.strip() for item in value[1:-1].split(",") if item.strip()]
    return [value] if value else []


def parse_ci(text):
    """Returns `(jobs, order)` for the jobs section of the ci workflow.

    Each job maps to `name`, `runs_on`, `needs` (a list), `strategy` (whether the
    job declares a matrix strategy), `steps` (step names) and `body` (the verbatim
    text of the job, for assertions about literal values).
    """
    lines = text.replace("\r\n", "\n").split("\n")
    try:
        start = lines.index("jobs:")
    except ValueError:
        raise AssertionError("the workflow has no `jobs:` key")

    jobs = {}
    order = []
    current = None
    needs_block = False
    for line in lines[start + 1 :]:
        if not line.strip():
            continue
        indent = len(line) - len(line.lstrip(" "))
        stripped = line.strip()

        if indent == 0:
            # A top-level key ends the jobs section.
            break
        if indent == 2 and stripped.endswith(":") and not stripped.startswith("- "):
            current = stripped[:-1]
            jobs[current] = {
                "name": None,
                "runs_on": None,
                "needs": [],
                "strategy": False,
                "steps": [],
                "body": [],
            }
            order.append(current)
            needs_block = False
            continue
        if current is None:
            continue
        jobs[current]["body"].append(line)

        if indent == 4:
            needs_block = False
            if stripped == "strategy:":
                jobs[current]["strategy"] = True
            elif stripped.startswith("name:"):
                jobs[current]["name"] = stripped[len("name:") :].strip()
            elif stripped.startswith("runs-on:"):
                jobs[current]["runs_on"] = stripped[len("runs-on:") :].strip()
            elif stripped.startswith("needs:"):
                value = stripped[len("needs:") :].strip()
                jobs[current]["needs"] = _as_needs(value)
                needs_block = not value
        elif indent == 6 and needs_block and stripped.startswith("- "):
            jobs[current]["needs"].append(stripped[2:].strip())
        elif indent >= 6 and stripped.startswith("- name:"):
            jobs[current]["steps"].append(stripped[len("- name:") :].strip())

    for job in jobs.values():
        job["body"] = "\n".join(job["body"])
    return jobs, order


def load_jobs():
    """Returns the job mapping of the ci workflow."""
    return parse_ci(CI_PATH.read_text(encoding="utf-8"))[0]


def upload_names(body):
    """Returns the `name:` values of the upload-artifact steps of one job."""
    names = []
    in_upload = False
    for line in body.split("\n"):
        stripped = line.strip()
        if stripped.startswith("- "):
            in_upload = "actions/upload-artifact" in stripped
            continue
        if "actions/upload-artifact" in stripped:
            in_upload = True
            continue
        if in_upload and re.match(r"^name:\s*\S", stripped):
            names.append(stripped[len("name:") :].strip())
            in_upload = False
    return names


class WorkflowTopologyTest(unittest.TestCase):
    def setUp(self):
        self.jobs = load_jobs()

    def test_platform_builds_are_separate_jobs(self):
        """A single matrix job would make every dependency wait for both platforms."""
        self.assertNotIn("build", self.jobs)
        self.assertIn("build-windows-x64", self.jobs)
        self.assertIn("build-linux-x64", self.jobs)
        for job_id in ("build-windows-x64", "build-linux-x64"):
            job = self.jobs[job_id]
            self.assertFalse(job["strategy"], f"{job_id} still declares a matrix strategy")
            self.assertNotIn("matrix.", job["body"], f"{job_id} still references matrix values")

    def test_image_waits_for_linux_only(self):
        """The image is assembled from the Linux package and must not wait for Windows."""
        self.assertEqual(self.jobs["image"]["needs"], ["build-linux-x64"])
        image = self.jobs["image"]["body"]
        self.assertIn("doudizhu-linux-x64", image)
        self.assertNotIn("doudizhu-windows-x64", image)

    def test_deploy_waits_for_docs_only(self):
        self.assertEqual(self.jobs["deploy-pages"]["needs"], ["docs"])

    def test_each_build_targets_its_own_platform(self):
        """The release workflow downloads these package names, so they must stay stable."""
        windows = self.jobs["build-windows-x64"]
        linux = self.jobs["build-linux-x64"]
        self.assertEqual(windows["runs_on"], "windows-latest")
        self.assertEqual(linux["runs_on"], "ubuntu-latest")
        self.assertIn("doudizhu-windows-x64.zip", windows["body"])
        self.assertIn("DDNet-*-win64.zip", windows["body"])
        self.assertIn("doudizhu-linux-x64.tar.xz", linux["body"])
        self.assertIn("DDNet-*-linux_x86_64.tar.xz", linux["body"])

    def test_only_the_linux_build_uploads_the_shared_archive(self):
        """One `doudizhu-assets` artifact only: two same-named ones were ambiguous."""
        self.assertIn("doudizhu-assets", upload_names(self.jobs["build-linux-x64"]["body"]))
        self.assertNotIn("doudizhu-assets", upload_names(self.jobs["build-windows-x64"]["body"]))

    def test_entrypoint_tests_run_on_linux_only(self):
        """The entrypoint is POSIX shell and only ever runs inside the container."""
        self.assertIn("Run the container entrypoint tests", self.jobs["build-linux-x64"]["steps"])
        self.assertNotIn("Run the container entrypoint tests", self.jobs["build-windows-x64"]["steps"])

    def test_both_builds_check_out_submodules(self):
        for job_id in ("build-windows-x64", "build-linux-x64"):
            self.assertIn("submodules: recursive", self.jobs[job_id]["body"], f"{job_id} must check out submodules")

    def test_parser_covers_every_job(self):
        """The scanner must not silently skip a job, or the assertions above mean nothing."""
        jobs, order = parse_ci(CI_PATH.read_text(encoding="utf-8"))
        self.assertEqual(list(jobs), order)
        self.assertGreaterEqual(len(jobs), 5)
        for job_id, job in jobs.items():
            self.assertTrue(job["name"], f"{job_id} has no name")
            self.assertTrue(job["runs_on"], f"{job_id} has no runs-on")
            self.assertTrue(job["steps"], f"{job_id} has no step names")
            self.assertTrue(job["body"], f"{job_id} has no body")


if __name__ == "__main__":
    unittest.main()
