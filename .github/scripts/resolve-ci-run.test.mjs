import assert from "node:assert/strict";
import { createServer } from "node:http";
import { after, before, beforeEach, describe, it } from "node:test";

import {
  ReleaseResolutionError,
  isCiRunForCommit,
  resolveReleaseRun,
  selectSuccessfulRun,
  validateVersion,
} from "./resolve-ci-run.mjs";

const REPOSITORY = "owner/repo";
const TAG = "v1.2.3";
const TAG_SHA = "a".repeat(40);
const OTHER_SHA = "b".repeat(40);
const WORKFLOW_ID = 42;

/** Minimal GitHub API double: keeps the resolver honest about its requests. */
function createApi() {
  const state = { tagMissing: false, annotatedTag: false, tagSha: TAG_SHA, workflowId: WORKFLOW_ID };
  const runs = new Map();
  const requests = [];

  const server = createServer((req, res) => {
    const url = new URL(req.url, "http://127.0.0.1");
    requests.push(url.pathname + url.search);
    const send = (status, body) => {
      res.writeHead(status, { "content-type": "application/json" });
      res.end(JSON.stringify(body));
    };

    if (req.headers.authorization !== "Bearer test-token") return send(401, { message: "bad token" });

    if (url.pathname === "/repos/owner/repo/actions/workflows/ci.yml") {
      return send(200, { id: state.workflowId, path: ".github/workflows/ci.yml" });
    }

    const tagMatch = url.pathname.match(/^\/repos\/owner\/repo\/git\/ref\/tags\/(.+)$/);
    if (tagMatch) {
      if (state.tagMissing) return send(404, { message: "Not Found" });
      return send(200, {
        object: state.annotatedTag
          ? { type: "tag", sha: "c".repeat(40) }
          : { type: "commit", sha: state.tagSha ?? TAG_SHA },
      });
    }

    const annotatedMatch = url.pathname.match(/^\/repos\/owner\/repo\/git\/tags\/(.+)$/);
    if (annotatedMatch) {
      return send(200, { object: { type: "commit", sha: state.tagSha ?? TAG_SHA } });
    }

    const runMatch = url.pathname.match(/^\/repos\/owner\/repo\/actions\/runs\/(\d+)$/);
    if (runMatch) {
      const run = runs.get(Number(runMatch[1]));
      return run ? send(200, run) : send(404, { message: "Not Found" });
    }

    const listMatch = url.pathname.match(/^\/repos\/owner\/repo\/actions\/workflows\/(\d+)\/runs$/);
    if (listMatch) {
      const matching = [...runs.values()].filter(
        (run) => run.head_sha === url.searchParams.get("head_sha"),
      );
      return send(200, { workflow_runs: matching });
    }

    return send(404, { message: "Not Found" });
  });

  return {
    state,
    runs,
    requests,
    server,
    async start() {
      await new Promise((resolve) => server.listen(0, "127.0.0.1", resolve));
      return `http://127.0.0.1:${server.address().port}`;
    },
    async stop() {
      await new Promise((resolve) => server.close(resolve));
    },
  };
}

function makeRun(overrides = {}) {
  return {
    id: 1001,
    workflow_id: WORKFLOW_ID,
    path: ".github/workflows/ci.yml",
    event: "push",
    head_branch: "main",
    head_sha: TAG_SHA,
    status: "completed",
    conclusion: "success",
    created_at: "2026-01-01T00:00:00Z",
    html_url: "https://example.test/runs/1001",
    ...overrides,
  };
}

describe("validateVersion", () => {
  it("accepts release tags", () => {
    assert.equal(validateVersion("v0.0.1-beta4"), "v0.0.1-beta4");
  });

  it("rejects values that are not valid docker tags", () => {
    assert.throws(() => validateVersion("-bad"), ReleaseResolutionError);
    assert.throws(() => validateVersion(""), ReleaseResolutionError);
    assert.throws(() => validateVersion("a".repeat(129)), ReleaseResolutionError);
  });
});

describe("isCiRunForCommit", () => {
  const expected = { headSha: TAG_SHA, workflowId: WORKFLOW_ID };

  it("accepts the ci main push of the commit", () => {
    assert.equal(isCiRunForCommit(makeRun(), expected), true);
  });

  it("accepts the ci dispatch of the same main commit", () => {
    // A commit pushed by another workflow's token has only this run.
    assert.equal(isCiRunForCommit(makeRun({ event: "workflow_dispatch" }), expected), true);
  });

  it("rejects another commit, branch, event, path or workflow", () => {
    assert.equal(isCiRunForCommit(makeRun({ head_sha: OTHER_SHA }), expected), false);
    assert.equal(isCiRunForCommit(makeRun({ head_branch: "release" }), expected), false);
    assert.equal(isCiRunForCommit(makeRun({ event: "pull_request" }), expected), false);
    assert.equal(isCiRunForCommit(makeRun({ event: "repository_dispatch" }), expected), false);
    assert.equal(isCiRunForCommit(makeRun({ path: ".github/workflows/other.yml" }), expected), false);
    assert.equal(isCiRunForCommit(makeRun({ workflow_id: 7 }), expected), false);
  });
});

describe("selectSuccessfulRun", () => {
  const expected = { headSha: TAG_SHA, workflowId: WORKFLOW_ID };

  it("returns the newest success", () => {
    const older = makeRun({ id: 1, created_at: "2026-01-01T00:00:00Z" });
    const newer = makeRun({ id: 2, created_at: "2026-01-02T00:00:00Z" });
    assert.equal(selectSuccessfulRun([older, newer], expected).id, 2);
  });

  it("fails instead of waiting when the only run is in progress", () => {
    const running = makeRun({ status: "in_progress", conclusion: null });
    assert.throws(() => selectSuccessfulRun([running], expected), /has no successful ci run/);
  });

  it("fails when the only run failed", () => {
    const failed = makeRun({ conclusion: "failure" });
    assert.throws(() => selectSuccessfulRun([failed], expected), /has no successful ci run/);
  });

  it("fails when the commit has no ci run at all", () => {
    assert.throws(() => selectSuccessfulRun([], expected), /no ci run on 'main'/);
  });
});

describe("resolveReleaseRun", () => {
  let api;
  let apiRoot;

  before(async () => {
    api = createApi();
    apiRoot = await api.start();
  });

  after(async () => {
    await api.stop();
  });

  beforeEach(() => {
    api.state.tagMissing = false;
    api.state.annotatedTag = false;
    api.state.tagSha = TAG_SHA;
    api.state.workflowId = WORKFLOW_ID;
    api.runs.clear();
    api.requests.length = 0;
  });

  const resolve = (overrides = {}) =>
    resolveReleaseRun({
      version: TAG,
      ciRunId: "",
      pushedSha: TAG_SHA,
      repository: REPOSITORY,
      token: "test-token",
      apiRoot,
      ...overrides,
    });

  it("resolves an annotated tag to the successful ci run of its commit", async () => {
    api.state.annotatedTag = true;
    api.runs.set(1001, makeRun());
    const result = await resolve();
    assert.equal(result.runId, 1001);
    assert.equal(result.headSha, TAG_SHA);
    assert.equal(result.tag, TAG);
    assert.equal(result.runUrl, "https://example.test/runs/1001");
  });

  it("refuses a tag that does not exist", async () => {
    api.state.tagMissing = true;
    await assert.rejects(resolve(), /does not exist/);
  });

  it("refuses a pushed commit that differs from the tag commit", async () => {
    api.runs.set(1001, makeRun());
    await assert.rejects(resolve({ pushedSha: OTHER_SHA }), /peels to .* but the pushed commit is/);
  });

  it("refuses a run that is still running", async () => {
    api.runs.set(1001, makeRun({ status: "in_progress", conclusion: null }));
    await assert.rejects(resolve(), /has no successful ci run/);
  });

  it("refuses a manual ci_run_id from another commit", async () => {
    api.runs.set(2002, makeRun({ id: 2002, head_sha: OTHER_SHA }));
    await assert.rejects(resolve({ ciRunId: "2002" }), /is not a ci run of 'main'/);
  });

  it("refuses a manual ci_run_id that does not exist", async () => {
    await assert.rejects(resolve({ ciRunId: "9999" }), /does not exist/);
  });

  it("resolves a dispatch-only commit, as pushed by the render workflow", async () => {
    api.runs.set(4004, makeRun({ id: 4004, event: "workflow_dispatch" }));
    const result = await resolve();
    assert.equal(result.runId, 4004);
    assert.equal(result.headSha, TAG_SHA);
    // The listing must not filter by event any more, or the dispatch is invisible.
    assert.equal(
      api.requests.some((request) => request.includes("event=")),
      false,
      api.requests.join("\n"),
    );
  });

  it("accepts a manual ci_run_id for the same commit after re-checking it", async () => {
    api.runs.set(3003, makeRun({ id: 3003 }));
    const result = await resolve({ ciRunId: "3003" });
    assert.equal(result.runId, 3003);
  });

  it("rejects a non numeric manual ci_run_id", async () => {
    await assert.rejects(resolve({ ciRunId: "abc" }), /must be numeric/);
  });
});
