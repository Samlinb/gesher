'use strict';

const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const cla = require('./cla.js');
const APP_SLUG = 'gesher-runtime-automation';
const APP_BOT = { id: 358279050, login: `${APP_SLUG}[bot]`, type: 'Bot' };
const ACTIONS_BOT = { id: 41898282, login: 'github-actions[bot]', type: 'Bot' };

function status(sha = 'head-1', extra = {}) {
  return { id: 1, sha, context: 'CLA', state: 'failure',
    description: '@contributor has not signed the CLA yet',
    url: `https://api.github.com/repos/gesher-runtime/gesher/statuses/${sha}`,
    creator: { ...APP_BOT }, ...extra };
}

function pr(number, login = 'contributor', extra = {}) {
  return { number, state: 'open', draft: false,
    user: { login, type: 'User' },
    head: { sha: `head-${number}`, repo: { full_name: 'contributor/fork' } }, ...extra };
}

function fixture(t, { prs = [pr(1)], signed = [], comments = [], statuses = [],
  appSlug = APP_SLUG } = {}) {
  const root = fs.mkdtempSync(path.join(os.tmpdir(), 'gesher-cla-test-'));
  fs.mkdirSync(path.join(root, '.github/cla'), { recursive: true });
  fs.writeFileSync(path.join(root, '.github/cla/signatures.json'), JSON.stringify({ signed }));
  const previous = process.env.GITHUB_WORKSPACE;
  process.env.GITHUB_WORKSPACE = root;
  t.after(() => {
    if (previous === undefined) delete process.env.GITHUB_WORKSPACE;
    else process.env.GITHUB_WORKSPACE = previous;
    fs.rmSync(root, { recursive: true, force: true });
  });
  const calls = { statuses: [], statusReads: [], statusAttempts: [], created: [], updated: [],
    signatures: [], reads: [], errors: [] };
  const live = new Map(prs.map((p) => [p.number, p]));
  const persisted = { signed: [...signed] };
  const history = structuredClone(statuses);
  let nextStatusId = Math.max(0, ...history.map((s) => s.id || 0)) + 1;
  const failures = { pulls: new Set(), statusReads: new Set(), statusWrites: new Set(),
    comments: new Set() };
  const rest = {
    pulls: {
      list: () => {},
      get: async ({ pull_number }) => {
        calls.reads.push(pull_number);
        if (failures.pulls.has(pull_number)) throw new Error('PR metadata unavailable');
        assert.ok(live.has(pull_number), `Unknown PR ${pull_number}`);
        return { data: structuredClone(live.get(pull_number)) };
      },
    },
    issues: {
      listComments: () => {},
      createComment: async (args) => {
        if (failures.comments.has(args.issue_number)) throw new Error('Comment publication unavailable');
        calls.created.push(args);
        comments.push({ ...args, id: comments.length + 100,
          user: { ...(appSlug ? APP_BOT : ACTIONS_BOT) } });
      },
      updateComment: async (args) => {
        calls.updated.push(args);
        const comment = comments.find((c) => c.id === args.comment_id);
        assert.ok(comment);
        comment.body = args.body;
      },
    },
    repos: {
      listCommitStatusesForRef: async (args) => {
        calls.statusReads.push(args);
        assert.equal(args.page, 1);
        assert.equal(args.per_page, 100);
        assert.equal(args.headers['cache-control'], 'no-cache');
        if (failures.statusReads.has(args.ref)) throw new Error('Status listing unavailable');
        return { data: structuredClone(history.filter((s) => s.sha === args.ref).slice(0, 100)) };
      },
      createCommitStatus: async (args) => {
        calls.statusAttempts.push(args);
        if (failures.statusWrites.has(args.sha)) throw new Error('Status publication unavailable');
        calls.statuses.push(args);
        const receipt = status(args.sha, { ...args, id: nextStatusId++,
          creator: { ...(appSlug ? APP_BOT : ACTIONS_BOT) } });
        history.unshift(receipt);
        return { data: structuredClone(receipt) };
      },
      getContent: async (args) => {
        assert.equal(args.ref, 'main');
        return { data: { sha: 'signature-file-version',
          content: Buffer.from(JSON.stringify(persisted)).toString('base64') } };
      },
      createOrUpdateFileContents: async (args) => {
        calls.signatures.push(args);
        assert.equal(args.branch, 'main');
        assert.equal(args.sha, 'signature-file-version');
        persisted.signed = JSON.parse(Buffer.from(args.content, 'base64').toString()).signed;
      },
    },
  };
  const github = { rest, paginate: async (method, args) => {
    if (method === rest.pulls.list) {
      assert.equal(args.state, 'open');
      return [...live.values()].filter((p) => p.state === 'open').map((p) => structuredClone(p));
    }
    assert.equal(method, rest.issues.listComments);
    return comments.filter((c) => c.issue_number === args.issue_number);
  } };
  const invoke = (eventName, payload = {}) => {
    // Each serialized workflow checks out the current default-branch registry.
    fs.writeFileSync(path.join(root, '.github/cla/signatures.json'), JSON.stringify(persisted));
    return cla.run({ github, appSlug,
      context: { repo: { owner: 'gesher-runtime', repo: 'gesher' }, eventName,
        payload: { repository: { default_branch: 'main' }, ...payload } },
      core: { info() {}, error(message) { calls.errors.push(message); } },
    });
  };
  return { invoke, live, calls, persisted, history, comments, failures };
}

function comment(number, body, login = 'contributor', type = 'User') {
  return { issue: { number, pull_request: {} }, comment: { body, user: { login, type } } };
}

test('fork CI with empty PR metadata publishes failure and one actionable reminder', async (t) => {
  const f = fixture(t, { prs: [pr(1), pr(2)] });
  const event = { workflow_run: { event: 'pull_request', head_sha: 'head-1',
    head_repository: { full_name: 'contributor/fork' }, pull_requests: [] } };
  await f.invoke('workflow_run', event);
  await f.invoke('workflow_run', event);
  assert.deepEqual(f.calls.statuses.map((s) => [s.sha, s.state]),
    [['head-1', 'failure']]);
  assert.equal(f.calls.created.length, 1);
  assert.match(f.calls.created[0].body, /@contributor/);
  assert.ok(f.calls.created[0].body.includes(cla.CLA_PHRASE));
  assert.equal(f.calls.signatures.length, 0);
});

test('stale CI and a different fork never publish a current-head result', async (t) => {
  const f = fixture(t, { signed: [{ login: 'contributor' }] });
  for (const [head_sha, full_name] of [['old-head', 'contributor/fork'], ['head-1', 'other/fork']]) {
    await f.invoke('workflow_run', { workflow_run: { event: 'pull_request', head_sha,
      head_repository: { full_name }, pull_requests: [{ number: 1 }] } });
  }
  assert.equal(f.calls.statuses.length, 0);
  assert.equal(f.calls.created.length, 0);
});

test('schedule checks signed, unsigned and bot authors while skipping drafts and closed PRs', async (t) => {
  const f = fixture(t, { prs: [pr(1), pr(2, 'signed-author'), pr(3, 'robot[bot]',
    { user: { login: 'robot[bot]', type: 'Bot' } }), pr(4, 'contributor', { draft: true }),
    pr(5, 'contributor', { state: 'closed' })], signed: [{ login: 'SIGNED-AUTHOR' }] });
  await f.invoke('schedule');
  assert.deepEqual(f.calls.statuses.map((s) => [s.sha, s.state]),
    [['head-1', 'failure'], ['head-2', 'success'], ['head-3', 'success']]);
  assert.deepEqual(f.calls.created.map((c) => c.issue_number), [1]);
});

test('human comments recheck without recording a signature; a human marker cannot suppress a reminder', async (t) => {
  const f = fixture(t, { comments: [{ id: 9, issue_number: 1,
    user: { login: 'contributor', type: 'User' }, body: cla.BOT_MARKER }] });
  await f.invoke('issue_comment', comment(1, 'Please recheck this PR.'));
  assert.equal(f.calls.statuses[0].state, 'failure');
  assert.equal(f.calls.signatures.length, 0);
  assert.equal(f.calls.created.length, 1);
  assert.equal(f.calls.updated.length, 0);
});

for (const [label, user] of Object.entries({
  'an unrelated bot': { id: 1234567, login: 'other-automation[bot]', type: 'Bot' },
  'the expected login with a different ID': { ...APP_BOT, id: 7 },
  'a missing creator': undefined,
})) {
  test(`a marker from ${label} cannot own or suppress the CLA reminder`, async (t) => {
    const original = `Another discussion message copied this marker: ${cla.BOT_MARKER}`;
    const f = fixture(t, { comments: [{ id: 9, issue_number: 1, user, body: original }] });
    await f.invoke('schedule');
    assert.equal(f.calls.updated.length, 0);
    assert.equal(f.calls.created.length, 1);
    assert.equal(f.comments[0].body, original);
    assert.ok(f.calls.created[0].body.includes(cla.CLA_PHRASE));
    await f.invoke('schedule');
    assert.equal(f.calls.created.length, 1);
    assert.equal(f.calls.updated.length, 0);
  });
}

for (const user of [APP_BOT, ACTIONS_BOT]) {
  test(`an existing reminder from ${user.login} is reused and acknowledges the contributor's signature`, async (t) => {
    const f = fixture(t, { comments: [{ id: 10, issue_number: 1, user,
      body: cla.buildRequestComment('contributor', 'gesher-runtime/gesher') }] });
    await f.invoke('schedule');
    assert.equal(f.calls.created.length + f.calls.updated.length, 0);
    await f.invoke('issue_comment', comment(1, cla.CLA_PHRASE));
    assert.equal(f.calls.created.length, 0);
    assert.equal(f.calls.updated.length, 1);
    assert.equal(f.calls.updated[0].comment_id, 10);
    assert.match(f.calls.updated[0].body, /@contributor, your CLA signature has been recorded/);
    await f.invoke('schedule');
    assert.equal(f.calls.updated.length, 1);
  });
}

test('an exact own signature records once and rechecks all of that author’s open current heads', async (t) => {
  const f = fixture(t, { prs: [pr(1), pr(2), pr(3, 'different'), pr(4, 'contributor', { draft: true })],
    comments: [{ id: 10, issue_number: 2, user: { ...APP_BOT },
      body: cla.buildRequestComment('contributor', 'gesher-runtime/gesher') }] });
  await f.invoke('issue_comment', comment(1, `  ${cla.CLA_PHRASE}\n`));
  assert.equal(f.calls.signatures.length, 1);
  assert.deepEqual(f.persisted.signed.map((s) => s.login), ['contributor']);
  assert.deepEqual(f.calls.statuses.map((s) => [s.sha, s.state]),
    [['head-1', 'success'], ['head-2', 'success']]);
  assert.equal(f.calls.created[0].issue_number, 1);
  assert.equal(f.calls.updated[0].comment_id, 10);
  assert.match(f.calls.updated[0].body, /has been recorded/);
});

test('a different commenter can sign only for themselves, never for the PR author', async (t) => {
  const f = fixture(t, { prs: [pr(1), pr(2, 'maintainer')] });
  await f.invoke('issue_comment', comment(1, cla.CLA_PHRASE, 'maintainer'));
  assert.deepEqual(f.persisted.signed.map((s) => s.login), ['maintainer']);
  assert.deepEqual(f.calls.statuses.map((s) => [s.sha, s.state]),
    [['head-1', 'failure'], ['head-2', 'success']]);
});

test('bot comments, non-PR comments and draft signatures produce no mutations', async (t) => {
  const f = fixture(t, { prs: [pr(1, 'contributor', { draft: true })] });
  await f.invoke('issue_comment', comment(1, cla.CLA_PHRASE, 'robot[bot]', 'Bot'));
  await f.invoke('issue_comment', { issue: { number: 1 }, comment: { body: cla.CLA_PHRASE } });
  await f.invoke('issue_comment', comment(1, cla.CLA_PHRASE));
  assert.equal(f.calls.signatures.length + f.calls.statuses.length + f.calls.created.length, 0);
});

test('manual recheck validates its selector and uses the live head', async (t) => {
  const f = fixture(t, { signed: [{ login: 'contributor' }] });
  f.live.get(1).head.sha = 'new-current-head';
  await f.invoke('workflow_dispatch', { inputs: { pull_request_number: '1' } });
  assert.equal(f.calls.statuses[0].sha, 'new-current-head');
  for (const value of ['-1', '0', '1;2', 'NaN', '9007199254740993']) {
    await assert.rejects(f.invoke('workflow_dispatch', { inputs: { pull_request_number: value } }),
      /positive pull request number/);
  }
  assert.equal(f.calls.statuses.length, 1);
});

test('non-PR CI does not publish a CLA result', async (t) => {
  const f = fixture(t);
  await f.invoke('workflow_run', { workflow_run: { event: 'push', head_sha: 'head-1',
    pull_requests: [{ number: 1 }] } });
  assert.equal(f.calls.statuses.length, 0);
});

test('legacy payload identity is replaced by the canonical PR author and head', async (t) => {
  const f = fixture(t);
  await f.invoke('pull_request_target', { pull_request: pr(1, 'pretend-signed',
    { head: { sha: 'payload-head' } }) });
  assert.equal(f.calls.statuses[0].sha, 'head-1');
  assert.equal(f.calls.statuses[0].state, 'failure');
  assert.match(f.calls.statuses[0].description, /@contributor/);
});

test('unchanged scheduled scans reuse the current receipt and still repair a missing reminder', async (t) => {
  const f = fixture(t, { statuses: [status('head-1', { context: 'cLa' })] });
  await f.invoke('schedule');
  await f.invoke('schedule');
  assert.equal(f.calls.statuses.length, 0);
  assert.equal(f.calls.created.length, 1);
  f.comments.length = 0;
  await f.invoke('schedule');
  assert.equal(f.calls.statuses.length, 0);
  assert.equal(f.calls.created.length, 2);
  assert.equal(f.calls.statusReads.length, 3);
});

test('an absent CLA receipt is published once despite other contexts on the same head', async (t) => {
  const f = fixture(t, { statuses: [status('head-1', { context: 'ci' })] });
  await f.invoke('schedule');
  await f.invoke('schedule');
  assert.equal(f.calls.statuses.length, 1);
  assert.equal(f.calls.statuses[0].state, 'failure');
});

for (const [label, change] of Object.entries({
  'different bot': { creator: { ...APP_BOT, login: 'another-app[bot]' } },
  'different bot ID': { creator: { ...APP_BOT, id: 7 } },
  'missing creator': { creator: undefined },
  'non-bot creator': { creator: { ...APP_BOT, type: 'User' } },
  'Actions receipt while App token is selected': { creator: ACTIONS_BOT },
  'another commit URL': { url: 'https://api.github.com/repos/gesher-runtime/gesher/statuses/old-head' },
  'different description': { description: 'Outdated CLA description' },
})) {
  test(`an equivalent-looking receipt from ${label} is not reused`, async (t) => {
    const f = fixture(t, { statuses: [status('head-1', change)] });
    await f.invoke('schedule');
    await f.invoke('schedule');
    assert.equal(f.calls.statuses.length, 1);
    assert.equal(f.calls.statuses[0].description, '@contributor has not signed the CLA yet');
  });
}

test('a newer foreign receipt cannot be hidden by an older matching trusted receipt', async (t) => {
  const f = fixture(t, { statuses: [status('head-1', { id: 2, creator: ACTIONS_BOT }), status()] });
  await f.invoke('schedule');
  assert.equal(f.calls.statuses.length, 1);
});

test('a genuine signature changes failure to success once across repeated scans and comments', async (t) => {
  const f = fixture(t);
  await f.invoke('schedule');
  await f.invoke('issue_comment', comment(1, cla.CLA_PHRASE));
  await f.invoke('schedule');
  await f.invoke('issue_comment', comment(1, cla.CLA_PHRASE));
  assert.deepEqual(f.calls.statuses.map((s) => s.state), ['failure', 'success']);
  assert.equal(f.calls.signatures.length, 1);
  assert.equal(f.calls.updated.length, 1);
  assert.match(f.comments[0].body, /has been recorded/);
});

test('a successful prior receipt does not sign an unsigned author', async (t) => {
  const f = fixture(t, { statuses: [status('head-1', { state: 'success',
    description: 'CLA signed by @contributor' })] });
  await f.invoke('schedule');
  assert.deepEqual(f.calls.statuses.map((s) => s.state), ['failure']);
  assert.equal(f.calls.signatures.length, 0);
  assert.ok(f.calls.created[0].body.includes(cla.CLA_PHRASE));
});

test('a new current head gets its own receipt instead of reusing an earlier commit', async (t) => {
  const f = fixture(t);
  await f.invoke('schedule');
  f.live.get(1).head.sha = 'new-current-head';
  await f.invoke('schedule');
  await f.invoke('schedule');
  assert.deepEqual(f.calls.statuses.map((s) => s.sha), ['head-1', 'new-current-head']);
});

test('status lookup is bounded to one page and republishes when the prior receipt is outside it', async (t) => {
  const statuses = Array.from({ length: 100 }, (_, index) => status('head-1', {
    id: 101 - index, context: `other-${index}`,
  }));
  statuses.push(status());
  const f = fixture(t, { statuses });
  await f.invoke('schedule');
  await f.invoke('schedule');
  assert.equal(f.calls.statusReads.length, 2);
  assert.equal(f.calls.statuses.length, 1);
});

test('the fallback Actions token reuses only its own authenticated receipt', async (t) => {
  const f = fixture(t, { appSlug: '', statuses: [status('head-1', { creator: ACTIONS_BOT })] });
  await f.invoke('schedule');
  assert.equal(f.calls.statuses.length, 0);
  f.history[0].creator = APP_BOT;
  await f.invoke('schedule');
  assert.equal(f.calls.statuses.length, 1);
});

test('an unexpected configured App cannot make CLA updates', async (t) => {
  const f = fixture(t, { appSlug: 'another-app' });
  await assert.rejects(f.invoke('schedule'), /Unexpected GitHub App/);
  assert.equal(f.calls.statusAttempts.length + f.calls.created.length + f.calls.signatures.length, 0);
});

for (const [boundary, key] of [['pulls', 1], ['statusReads', 'head-1'],
  ['statusWrites', 'head-1'], ['comments', 1]]) {
  test(`a ${boundary} failure does not starve later PRs and still fails the overall scan`, async (t) => {
    const f = fixture(t, { prs: [pr(1), pr(2)] });
    f.failures[boundary].add(key);
    await assert.rejects(f.invoke('schedule'), /CLA reconciliation failed for PRs: #1/);
    assert.ok(f.calls.statuses.some((s) => s.sha === 'head-2' && s.state === 'failure'));
    assert.ok(f.calls.created.some((c) => c.issue_number === 2));
    assert.equal(f.calls.errors.length, 1);
    assert.match(f.calls.errors[0], /PR #1/);
  });
}
