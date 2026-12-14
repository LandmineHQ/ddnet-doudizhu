# -*- coding: utf-8 -*-
"""Guards the ci job graph: the container image must not wait for Windows.

The two platform builds are separate jobs rather than one matrix job, because
GitHub only reports a matrix job as finished after every variant has completed.
A single matrix job therefore made the image job wait for the Windows build even
though the image is assembled from the Linux package alone. These tests fail if a
future edit merges the jobs back or re-adds the Windows dependency.
"""
import unittest
from pathlib import Path

import yaml

CI_PATH = Path(__file__).resolve().parents[2] / ".github" / "workflows" / "ci.yml"


def load_jobs():
    """Returns the `jobs` mapping of the ci workflow."""
    with CI_PATH.open(encoding="utf-8") as f:
        return yaml.safe_load(f)["jobs"]


def as_needs(job):
    """Returns a job's `needs` as a list, however the YAML spelled it."""
    needs = job.get("needs")
    if needs is None:
        return []
    return [needs] if isinstance(needs, str) else list(needs)


def step_names(job):
    return [step.get("name", "") for step in job.get("steps", [])]


def upload_names(job):
    return [
        step["with"]["name"]
        for step in job.get("steps", [])
        if str(step.get("uses", "")).startswith("actions/upload-artifact")
    ]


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
            self.assertNotIn("strategy", job, f"{job_id} still declares a matrix strategy")
            self.assertNotIn("matrix", yaml.safe_dump(job), f"{job_id} still references matrix values")

    def test_image_waits_for_linux_only(self):
        """The image is assembled from the Linux package and must not wait for Windows."""
        self.assertEqual(as_needs(self.jobs["image"]), ["build-linux-x64"])
        image = yaml.safe_dump(self.jobs["image"])
        self.assertIn("doudizhu-linux-x64", image)
        self.assertNotIn("doudizhu-windows-x64", image)

    def test_deploy_waits_for_docs_only(self):
        self.assertEqual(as_needs(self.jobs["deploy-pages"]), ["docs"])

    def test_each_build_uploads_its_own_package(self):
        """The release workflow downloads these names, so they must stay stable."""
        windows = yaml.safe_dump(self.jobs["build-windows-x64"])
        linux = yaml.safe_dump(self.jobs["build-linux-x64"])
        self.assertIn("doudizhu-windows-x64", windows)
        self.assertIn("DDNet-*-win64.zip", windows)
        self.assertIn("doudizhu-linux-x64", linux)
        self.assertIn("DDNet-*-linux_x86_64.tar.xz", linux)
        self.assertEqual(upload_names(self.jobs["build-windows-x64"]), ["${{ env.ARTIFACT }}"])

    def test_only_the_linux_build_uploads_the_shared_archive(self):
        """One `doudizhu-assets` artifact only: two same-named ones were ambiguous."""
        self.assertIn("doudizhu-assets", upload_names(self.jobs["build-linux-x64"]))
        self.assertNotIn("doudizhu-assets", upload_names(self.jobs["build-windows-x64"]))

    def test_entrypoint_tests_run_on_linux_only(self):
        """The entrypoint is POSIX shell and only ever runs inside the container."""
        self.assertIn("Run the container entrypoint tests", step_names(self.jobs["build-linux-x64"]))
        self.assertNotIn("Run the container entrypoint tests", step_names(self.jobs["build-windows-x64"]))

    def test_both_builds_check_out_submodules(self):
        for job_id in ("build-windows-x64", "build-linux-x64"):
            checkouts = [
                step
                for step in self.jobs[job_id]["steps"]
                if str(step.get("uses", "")).startswith("actions/checkout")
            ]
            self.assertEqual(len(checkouts), 1, f"{job_id} must check out exactly once")
            self.assertEqual(checkouts[0]["with"]["submodules"], "recursive")


if __name__ == "__main__":
    unittest.main()
