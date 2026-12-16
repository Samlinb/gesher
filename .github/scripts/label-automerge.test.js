'use strict';
const test = require('node:test');
const assert = require('node:assert/strict');
const controller = require('./label-automerge.js');
const appStatus = require('./app-qa-status.js');
const {world, authorWorld, HEAD, OTHER, T, APP_BOT} = require('./automerge-fixture.js');

test('label captures approval without native waiting before CI starts', async () => {
  const w = world({approved: false, runs: [], checks: []});
  await w.labeled();
  assert.equal(w.did('approve').length, 1);
  assert.equal(w.did('nativeWait').length, 0);
  assert.equal(w.did('nativeMerge').length, 0);
  assert.equal(w.did('status').at(-1)[1].state, 'pending');
  for (const action of ['merge', 'dispatch']) assert.equal(w.did(action).length, 0);
});

test('the deployed repository requires the Gesher App before PR or status writes', async () => {
  const w = world({approved: false, repositoryId: 1426153186});
  await assert.rejects(w.labeled(), /Gesher GitHub App is required/);
  assert.deepEqual(w.calls, []);
});

test('the App writes the receipt and GitHub Actions writes the verified status', async () => {
  const w = world({approved: false, repositoryId: 1426153186});
  w.useApp();
  await w.labeled();
  assert.equal(w.did('app-approve').length, 1);
  assert.equal(w.did('approve').length, 0);
  assert.equal(w.did('nativeWait').length, 0);
  assert.deepEqual(w.did('nativeMerge')[0][1], {id: 'PR_7', head: HEAD});
  assert.deepEqual(w.reviews[0].user, APP_BOT);
  assert.equal(w.did('status').at(-1)[1].state, 'success');
});

test('the App dismisses stale receipts from either trusted bot on a new head', async () => {
  const w = world();
  w.useApp();
  w.seedApproval();
  w.reviews[1].user = {...APP_BOT};
  w.pr.head.sha = OTHER;
  await w.pushed();
  assert.equal(w.did('app-dismiss').length, 2);
  assert.equal(w.did('app-removeLabel').length, 1);
  assert.equal(w.did('dismiss').length, 0);
  assert.equal(w.did('removeLabel').length, 0);
  assert.equal(w.did('status').at(-1)[1].state, 'pending');
});

test('CI failure removes the label and posts the explanation as the App', async () => {
  const w = world();
  w.useApp();
  Object.assign(w.runs[0], {status: 'completed', conclusion: 'failure'});
  await w.ciDone();
  assert.equal(w.did('app-removeLabel').length, 1);
  assert.equal(w.did('app-comment').length, 1);
  assert.equal(w.did('removeLabel').length, 0);
  assert.equal(w.did('comment').length, 0);
  assert.deepEqual(w.comments.at(-1).user, APP_BOT);
  assert.equal(w.did('status').at(-1)[1].state, 'pending');
});

for (const [name, change] of Object.entries({
  'missing label': w => {w.pr.labels = [];},
  draft: w => {w.pr.draft = true;},
  'wrong base': w => {w.pr.base.ref = 'other';},
  'changed head': w => {w.pr.head.sha = OTHER;},
  'revoked access': w => {w.permission = 'read';},
  'wrong account identity': w => {w.permissionUserId = 999;},
  'dismissed receipt': w => {w.reviews[0].state = 'DISMISSED';},
  'edited receipt': w => {w.approvalNodeOverride = {lastEditedAt: T(40)};},
  'foreign bot receipt': w => {w.reviews[0].user = {...APP_BOT, id: 888};},
  'non-bot receipt': w => {w.reviews[0].user = {...APP_BOT, type: 'User'};},
  'missing receipt': w => {w.reviews = [];},
  'creation-time label': w => {w.events[0].created_at = T(0);},
  'reopened PR': w => {w.events.push({id: 60, event: 'reopened', created_at: T(40)});},
  'retargeted PR': w => {w.events.push({id: 60, event: 'base_ref_changed', created_at: T(40)});},
  'force-pushed PR': w => {w.events.push({id: 60, event: 'head_ref_force_pushed', created_at: T(40)});},
})) {
  test(name + ' cannot authorize the queue', async () => {
    const w = world(); change(w);
    assert.equal(await controller.approved(w.github, 'o', 'r', w.pr), false);
  });
}

test('author first label after opening approves without a QA review', async () => {
  const w = authorWorld({approved: false});
  await w.labeled();
  assert.equal(w.did('nativeWait').length, 0);
  assert.deepEqual(w.did('nativeMerge')[0][1], {id: 'PR_7', head: HEAD});
  assert.equal(w.did('reviewNode').length, 0);
  assert.equal(w.did('removeLabel').length + w.did('app-removeLabel').length, 0);
});

for (const [name, change] of Object.entries({
  'creation-time': w => {w.events[0].created_at = T(0);},
  'before the opening boundary': w => {w.events[0].created_at = T(1);},
})) {
  test('author ' + name + ' label cannot authorize the queue', async () => {
    const w = authorWorld(); change(w);
    assert.equal(await controller.approved(w.github, 'o', 'r', w.pr), false);
  });
}

test('deliberate author relabel remains an explicit approval route', async () => {
  const w = authorWorld();
  w.events.unshift({...w.events[0], id: 40, created_at: T(10)});
  assert.equal(await controller.approved(w.github, 'o', 'r', w.pr), true);
});

test('removing a label revokes status and native waiting', async () => {
  const w = world({nativeAutoMethod: 'SQUASH'}); w.pr.labels = [];
  await w.fire('pull_request_target', {action: 'unlabeled', label: {name: 'automerge'}, pull_request: w.pr});
  assert.equal(w.did('status').at(-1)[1].state, 'pending');
  assert.equal(w.did('nativeCancel').length, 1);
  assert.equal(w.did('nativeWait').length, 0);
});

test('push cannot reuse receipt even if label remains', async () => {
  const w = world(); w.pr.head.sha = OTHER;
  await w.pushed();
  assert.equal(w.did('dismiss').length, 1);
  assert.equal(w.did('status').at(-1)[1].state, 'pending');
  assert.equal(w.did('nativeWait').length, 0);
  assert.equal(w.did('removeLabel').length, 1);
  assert.deepEqual(w.pr.labels, []);
});

test('a push removes an older label even before its approval job ran', async () => {
  const w = world({approved: false}); w.pr.head.sha = OTHER; w.pr.updated_at = T(40);
  await w.pushed();
  assert.equal(w.did('removeLabel').length, 1);
});

test('force-push invalidation removes an old label even when the head returns', async () => {
  const w = world();
  w.events.push({id: 60, event: 'head_ref_force_pushed', created_at: T(40)});
  await w.pushed();
  assert.equal(w.did('removeLabel').length, 1);
  assert.equal(w.did('nativeWait').length, 0);
});

test('a delayed push preserves a freshly applied label whose approval is pending', async () => {
  const w = world({approved: false}); w.pr.head.sha = OTHER;
  const push = structuredClone(w.pr); push.updated_at = T(40);
  w.events[0].created_at = T(41);
  await w.pushed(push);
  assert.equal(w.did('removeLabel').length, 0);
});

test('a delayed push preserves a fresh exact-head approval', async () => {
  const w = world(); w.pr.head.sha = OTHER; w.pr.updated_at = T(40);
  const push = structuredClone(w.pr);
  w.events.push({...w.events[0], id: 70, created_at: T(41)}); w.seedApproval();
  await w.pushed(push);
  assert.equal(w.did('removeLabel').length, 0);
});

for (const second of [39, 40, 41]) {
  test('an unrecorded label near the push timestamp stays unapproved: second ' + second, async () => {
    const w = world({approved: false}); w.pr.head.sha = OTHER;
    const push = structuredClone(w.pr); push.updated_at = T(40);
    w.events[0].created_at = T(second);
    await w.pushed(push);
    assert.equal(w.did('removeLabel').length, 0);
    assert.equal(w.did('nativeWait').length, 0);
    assert.equal(w.did('status').at(-1)[1].state, 'pending');
  });
}

test('an old push delivery cannot remove a label for a later head', async () => {
  const w = world({approved: false}); const push = structuredClone(w.pr);
  push.updated_at = T(50); w.pr.head.sha = OTHER;
  await w.pushed(push);
  assert.equal(w.did('removeLabel').length, 0);
});

test('a relabel during stale-label cleanup is preserved by event identity', async () => {
  const w = world(); w.pr.head.sha = OTHER;
  let reads = 0;
  w.hooks.events = () => {
    if (++reads === 2) w.events.push({...w.events[0], id: 70, created_at: T(41)});
  };
  await w.pushed();
  assert.equal(w.did('removeLabel').length, 0);
});

test('fork pushes remove stale labels using the target repository', async () => {
  const w = world(); w.pr.head.repo.id = 20; w.pr.head.sha = OTHER;
  await w.pushed();
  assert.equal(w.did('removeLabel').length, 1);
  assert.equal(w.did('removeLabel')[0][1].repo, 'r');
});

test('a head change during approval reads blocks authorization', async () => {
  const w = world(); w.hooks.approvalNode = () => {w.pr.head.sha = OTHER;};
  assert.equal(await controller.approved(w.github, 'o', 'r', structuredClone(w.pr)), false);
});

test('successful registered PR CI releases the gate without a second CI run', async () => {
  const w = world(); await w.ciDone();
  assert.equal(w.did('status').at(-1)[1].state, 'success');
  assert.equal(w.did('nativeWait').length, 0);
  assert.deepEqual(w.did('nativeMerge')[0][1], {id: 'PR_7', head: HEAD});
  assert.equal(w.did('dispatch').length, 0);
  assert.equal(w.did('merge').length, 0);
});

for (const [name, change] of Object.entries({
  missing: w => {w.runs = [];},
  pending: w => {w.runs[0].status = 'in_progress'; w.runs[0].conclusion = null;},
  manual: w => {w.runs[0].event = 'workflow_dispatch';},
  'different source repository': w => {w.runs[0].head_repository.id = 20;},
  'different target repository': w => {w.runs[0].repository.id = 20;},
  'wrong workflow identity': w => {w.runs[0].workflow_id = 90;},
  'wrong workflow path': w => {w.runs[0].path = '.github/workflows/other.yml';},
  'wrong branch': w => {w.runs[0].head_branch = 'other';},
  'missing gate': w => {w.checks = [];},
  'failed gate': w => {w.checks[0].conclusion = 'failure';},
  'different app': w => {w.checks[0].app.id = 1;},
  'different suite': w => {w.checks[0].check_suite.id = 90;},
  'invalid suite identity': w => {w.runs[0].check_suite_id = 0;},
})) {
  test(name + ' CI cannot release approval', async () => {
    const w = world(); change(w);
    await w.ciDone();
    assert.equal(w.did('status').at(-1)[1].state, 'pending');
    assert.equal(w.did('removeLabel').length, 0);
    assert.equal(w.did('comment').length, 0);
  });
}

function forkWorld() {
  const w = world(); w.pr.head.repo.id = 20;
  for (const run of w.runs) run.head_repository.id = 20;
  return w;
}

for (const index of [0, 1]) {
  test('fork workflow awaiting approval preserves label and resumes after CI: ' + index, async () => {
    const w = forkWorld();
    Object.assign(w.runs[index], {status: 'completed', conclusion: 'action_required'});
    w.checks = [];
    await w.ciDone();
    assert.equal(w.did('removeLabel').length, 0);
    assert.equal(w.did('comment').length, 0);
    assert.equal(w.did('status').at(-1)[1].state, 'pending');
    assert.equal(w.nativeAutoMethod, null);
    assert.equal(w.did('nativeMerge').length, 0);
    Object.assign(w.runs[index], {run_attempt: 2, conclusion: 'success'});
    w.checks = world().checks;
    await w.ciDone();
    assert.equal(w.did('status').at(-1)[1].state, 'success');
    assert.equal(w.did('removeLabel').length, 0);
    assert.equal(w.did('approve').length, 0);
  });
}

// A fork PR that changes .github/workflows is BLOCKED for a token without
// workflows write and CLEAN for the workflow-capable merge credential.
test('release state comes from the merge credential, not the read credential', async () => {
  const w = world();
  const botGraphql = w.github.graphql;
  w.github.graphql = async (query, args) => {
    if (!query.includes('mergeStateStatus')) return botGraphql(query, args);
    const result = await botGraphql(query, args);
    return {node: {...result.node, mergeStateStatus: 'BLOCKED'}};
  };
  const stateReads = [];
  w.mergeGithub = {graphql: async (query, args) => {
    if (query.includes('mergeStateStatus')) stateReads.push(args.id);
    return botGraphql(query, args);
  }};
  await w.ciDone();
  assert.ok(stateReads.length >= 1);
  assert.deepEqual(w.did('nativeMerge')[0][1], {id: 'PR_7', head: HEAD});
  assert.equal(w.dispatches.length, 0, 'no deferred release retry');
});

test('workflow-capable credential performs protected release and cancels old waiting', async () => {
  const w = world({approved: false});
  const botGraphql = w.github.graphql;
  const mutations = [];
  w.github.graphql = async (query, args) => {
    assert.doesNotMatch(query, /mutation/);
    assert.doesNotMatch(query, /mergeStateStatus/, 'release state is read with the merge credential');
    return botGraphql(query, args);
  };
  w.mergeGithub = {graphql: async (query, args) => {
    if (!query.includes('mutation')) {
      assert.match(query, /mergeStateStatus/);
      return botGraphql(query, args);
    }
    assert.match(query, /mergePullRequest|disablePullRequestAutoMerge/);
    assert.doesNotMatch(query, /enablePullRequestAutoMerge/);
    mutations.push(query);
    return botGraphql(query, args);
  }};
  await w.labeled();
  assert.equal(w.did('approve').length, 1);
  assert.equal(w.did('status').at(-1)[1].state, 'success');
  assert.deepEqual(w.did('nativeMerge')[0][1], {id: 'PR_7', head: HEAD});
  w.nativeAutoMethod = 'SQUASH';
  w.pr.labels = [];
  await w.fire('pull_request_target', {action: 'unlabeled', label: {name: 'automerge'}, pull_request: w.pr});
  assert.equal(w.did('status').at(-1)[1].state, 'pending');
  assert.equal(w.nativeAutoMethod, null);
  assert.equal(mutations.length, 2);
});

test('a rejected workflow-capable credential cannot release the QA gate', async () => {
  const w = world();
  w.mergeGithub = {graphql: async () => { throw new Error('workflows permission required'); }};
  await assert.rejects(w.ciDone(), /workflows permission required/);
  assert.equal(w.did('status').at(-1)[1].state, 'pending');
  assert.equal(w.nativeAutoMethod, null);
});

test('maintainer-enabled squash waiting is retired before pending CI and exact release', async () => {
  const w = world({nativeAutoMethod: 'SQUASH'});
  w.runs[0].status = 'in_progress'; w.runs[0].conclusion = null;
  await w.ciDone();
  assert.equal(w.did('status').at(-1)[1].state, 'pending');
  Object.assign(w.runs[0], {status: 'completed', conclusion: 'success'});
  await w.ciDone();
  assert.equal(w.did('status').at(-1)[1].state, 'success');
  assert.equal(w.nativeAutoMethod, null);
  assert.equal(w.did('nativeWait').length, 0);
  assert.equal(w.did('nativeCancel').length, 1);
  assert.deepEqual(w.did('nativeMerge')[0][1], {id: 'PR_7', head: HEAD});
});

test('a workflow-capable credential cannot authorize an unapproved head', async () => {
  const w = world(); w.pr.head.sha = OTHER;
  w.mergeGithub = {graphql: async () => { assert.fail('unapproved head must not enable waiting'); }};
  await w.ciDone(OTHER);
  assert.equal(w.did('status').at(-1)[1].state, 'pending');
  assert.equal(w.did('nativeWait').length, 0);
});

for (const conclusion of ['failure', 'timed_out', 'startup_failure']) {
  test(conclusion + ' revokes the label and native waiting with one short bot comment', async () => {
    const w = world({nativeAutoMethod: 'SQUASH'});
    w.runs[0].conclusion = conclusion;
    await w.ciDone();
    assert.deepEqual(w.pr.labels, []);
    assert.equal(w.did('removeLabel').length, 1);
    assert.equal(w.did('status').at(-1)[1].state, 'pending');
    assert.equal(w.nativeAutoMethod, null);
    assert.equal(w.did('nativeCancel').length, 1);
    assert.equal(w.did('comment').length, 1);
    assert.match(w.did('comment')[0][1].body, /^CI failed; removed `automerge`\./);
    assert.match(w.did('comment')[0][1].body, /https:\/\/github.com\/o\/r\/actions\/runs\/100/);
    assert.match(w.did('comment')[0][1].body, /gesher-automerge-ci-failed-v1/);
    await w.ciDone();
    assert.equal(w.did('comment').length, 1);
    assert.equal(w.did('dispatch').length, 0);
    assert.equal(w.did('merge').length, 0);
  });
}

test('ARM64 failure revokes approval even while the other workflow is pending', async () => {
  const w = world();
  w.runs[0].status = 'in_progress'; w.runs[0].conclusion = null;
  w.runs[1].conclusion = 'failure';
  await w.ciDone();
  assert.equal(w.did('removeLabel').length, 1);
  assert.match(w.did('comment')[0][1].body, /actions\/runs\/101/);
});

test('failure cleanup supports a fork without confusing source and target repositories', async () => {
  const w = forkWorld(); w.runs[0].conclusion = 'failure';
  await w.ciDone();
  assert.equal(w.did('removeLabel').length, 1);
  assert.equal(w.did('comment')[0][1].repo, 'r');
});

for (const state of ['in_progress', 'success']) {
  test('a delayed failure cannot revoke a current ' + state + ' rerun', async () => {
    const w = world(); w.runs[0].conclusion = 'failure';
    w.runDetailsOverride = {run_attempt: 2, status: state === 'success' ? 'completed' : state,
      conclusion: state === 'success' ? 'success' : null};
    await w.ciDone();
    assert.equal(w.did('removeLabel').length, 0);
    assert.equal(w.did('comment').length, 0);
    assert.equal(w.did('status').at(-1)[1].state, state === 'success' ? 'success' : 'pending');
  });
}

test('a rerun starting immediately before cleanup preserves the label', async () => {
  const w = world(); w.runs[0].conclusion = 'failure';
  w.hooks.runDetails = () => {
    if (w.did('runDetails').length === 2)
      Object.assign(w.runs[0], {run_attempt: 2, status: 'in_progress', conclusion: null});
  };
  await w.ciDone();
  assert.equal(w.did('removeLabel').length, 0);
  assert.equal(w.did('comment').length, 0);
});

test('a superseded failing run cannot revoke approval for a newer successful run', async () => {
  const w = world();
  const latest = {...structuredClone(w.runs[0]), id: 102, check_suite_id: 1002};
  w.runs[0].conclusion = 'failure'; w.runs.push(latest);
  w.checks[0].check_suite.id = 1002;
  await w.ciDone();
  assert.equal(w.did('removeLabel').length, 0);
  assert.equal(w.did('status').at(-1)[1].state, 'success');
});

test('a label reapplied during failed-run reads is preserved', async () => {
  const w = world(); w.runs[0].conclusion = 'failure';
  w.hooks.runDetails = () => {
    if (w.did('runDetails').length === 1)
      w.events.push({...w.events[0], id: 70, created_at: T(41)});
  };
  await w.ciDone();
  assert.equal(w.did('removeLabel').length, 0);
  assert.equal(w.did('comment').length, 0);
});

test('a push during failed-run cleanup preserves the newer head label', async () => {
  const w = world(); w.runs[0].conclusion = 'failure';
  w.hooks.runDetails = () => {
    if (w.did('runDetails').length === 2) w.pr.head.sha = OTHER;
  };
  await w.ciDone();
  assert.equal(w.did('removeLabel').length, 0);
  assert.equal(w.did('comment').length, 0);
});

test('a successful rerun after failure needs a fresh label', async () => {
  const w = world(); w.runs[0].conclusion = 'failure';
  await w.ciDone();
  Object.assign(w.runs[0], {run_attempt: 2, conclusion: 'success'});
  await w.ciDone();
  assert.equal(w.did('status').at(-1)[1].state, 'pending');
  assert.equal(w.nativeAutoMethod, null);
  assert.equal(w.did('comment').length, 1);
});

test('a collaborator label approves a fork head through the target repository', async () => {
  const w = forkWorld(); w.reviews = [];
  await w.labeled();
  assert.equal(w.did('approve').length, 1);
  assert.equal(w.did('nativeMerge')[0][1].head, HEAD);
  assert.equal(w.did('status').at(-1)[1].state, 'success');
});

test('fork CI completion locates the PR without relying on live association arrays', async () => {
  const w = forkWorld(); await w.ciDone();
  assert.equal(w.did('status').at(-1)[1].state, 'success');
});

test('a workflow from another fork cannot wake approval for this PR', async () => {
  const w = forkWorld(); await w.ciDone(HEAD, 90);
  assert.equal(w.did('status').length, 0);
});

test('fork review events need no write token; CI completion rechecks QA', async () => {
  const w = forkWorld();
  await w.fire('pull_request_review', {action: 'edited', pull_request: w.pr});
  assert.equal(w.calls.length, 0);
  w.reviews[0].state = 'DISMISSED';
  await w.ciDone();
  assert.equal(w.did('status').at(-1)[1].state, 'pending');
});

test('a preexisting merge-method request is cancelled before protected squash release', async () => {
  const w = world({nativeAutoMethod: 'MERGE'}); await w.ciDone();
  assert.equal(w.did('nativeCancel').length, 1);
  assert.equal(w.nativeAutoMethod, null);
  assert.deepEqual(w.did('nativeMerge')[0][1], {id: 'PR_7', head: HEAD});
  assert.equal(w.did('status')[0][1].state, 'pending');
});

test('targeted reconciliation reuses existing approval without creating reviews', async () => {
  const w = world();
  await w.fire('workflow_dispatch', {inputs: {pull_request_number: '7'}});
  assert.equal(w.did('listPRs').length, 0);
  assert.equal(w.did('approve').length, 0);
  assert.equal(w.did('status').at(-1)[1].state, 'success');
});

test('invalid targeted reconciliation is rejected before any API call', async () => {
  const w = world();
  await assert.rejects(w.fire('workflow_dispatch', {inputs: {pull_request_number: '7;other'}}));
  assert.equal(w.calls.length, 0);
});

function appStatusWorld(over = {}) {
  const w = world({repositoryId: 1426153186, appQaStatus: true,
    appId: appStatus.APP_ID, appInstallationId: appStatus.INSTALLATION_ID,
    nativePolicy: {contexts: [appStatus.APP_STATUS]}, ...over});
  w.useApp();
  return w;
}

function lastStatus(w, context) {
  return w.statuses.filter(s => s.context === context).sort((a, b) => b.id - a.id)[0];
}

function bothStates(w, state) {
  const checks = (w.rules || []).filter(rule => rule.type === 'required_status_checks')
    .flatMap(rule => rule.parameters.required_status_checks);
  const appOnly = checks.some(c => c.context === appStatus.APP_STATUS && c.integration_id === appStatus.APP_ID) &&
    !checks.some(c => c.context === appStatus.STATUS);
  if (w.appQaStatus && appOnly) assert.equal(w.did('status').length, 0, 'no legacy publication in App-only mode');
  else assert.equal(lastStatus(w, appStatus.STATUS)?.state, state);
  assert.equal(lastStatus(w, appStatus.APP_STATUS)?.state, state);
}

// A revocation is pending like the label-recorded receipt; its description
// tells the two apart, so a revocation cannot pass as a recorded label.
function bothRevoked(w) {
  bothStates(w, 'pending');
  const descriptions = [appStatus.STATUS, appStatus.APP_STATUS]
    .map(context => lastStatus(w, context)).filter(Boolean).map(s => s.description);
  assert.ok(descriptions.length > 0);
  for (const d of descriptions) assert.equal(d, WAITING_FOR_LABEL);
}

// Revocation and the label-recorded receipt are both pending; only the
// receipt waiting for CI is the in-flight publication these fixtures hide.
const WAITING_FOR_CI = 'Authorized label recorded; waiting for required PR CI';
const WAITING_FOR_LABEL = 'Waiting for a fresh authorized automerge label/QA on this head';
const inFlight = status => status?.state === 'pending' && status.description === WAITING_FOR_CI;

test('real combined-status API shape authenticates the immutable App receipt without creator', async () => {
  const w = appStatusWorld({combinedOmitsCreator: true});
  await w.ciDone();
  bothStates(w, 'success');
  assert.equal(w.did('nativeMerge').length, 1);
});

test('omitted combined creator cannot hide a replacement status ID', async () => {
  const w = appStatusWorld({combinedOmitsCreator: true});
  let replaced = false;
  w.hooks.statuses = () => {
    const latest = lastStatus(w, appStatus.APP_STATUS);
    if (!replaced && latest?.state === 'success') {
      replaced = true;
      w.statuses.unshift({...latest, id: w.nextStatusId++});
    }
  };
  await assert.rejects(w.ciDone(), /missing, replaced or from a different source/);
  assert.equal(w.did('nativeMerge').length, 0);
});

for (const stale of ['missing', 'older']) {
  test(`App publication tolerates briefly ${stale} combined status without rewriting the receipt`, async () => {
    const w = appStatusWorld({combinedOmitsCreator: true});
    let reads = 0;
    w.combinedStatusView = rows => {
      if (reads++ >= 2) return rows;
      return stale === 'missing' ? [] : [{id: 1, context: appStatus.APP_STATUS, state: 'failure',
        creator: {...APP_BOT}, url: `https://api.github.com/repos/o/r/statuses/${HEAD}`}];
    };
    await w.ciDone();
    bothStates(w, 'success');
    assert.equal(w.did('nativeMerge').length, 1);
    assert.deepEqual(w.did('app-status').map(([, args]) => args.state), ['pending', 'success']);
    assert.ok(w.did('statuses').every(([, args]) => args.headers?.['cache-control'] === 'no-cache'));
  });
}

test('publication visibility retries are bounded and never release an unseen receipt', async () => {
  const w = appStatusWorld();
  let hiddenReads = 0;
  w.combinedStatusView = rows => {
    if (!inFlight(rows.find(s => s.context === appStatus.APP_STATUS))) return rows;
    hiddenReads++;
    return [];
  };
  await assert.rejects(w.ciDone(), /expected \d+\/pending; observed missing\/missing/);
  assert.equal(hiddenReads, appStatus.READBACK.attempts);
  assert.deepEqual(w.did('app-status').map(([, args]) => args.description),
    [WAITING_FOR_CI, WAITING_FOR_LABEL]);
  bothRevoked(w);
  assert.equal(w.did('nativeMerge').length, 0);
});

test('a newer receipt during visibility retry fails immediately instead of waiting it out', async () => {
  const w = appStatusWorld();
  let pendingReads = 0;
  w.combinedStatusView = rows => {
    const latest = rows.find(s => s.context === appStatus.APP_STATUS);
    if (!inFlight(latest)) return rows;
    if (++pendingReads === 1) return [];
    return [{...latest, id: latest.id + 1, creator: {...APP_BOT, id: 123}}];
  };
  await assert.rejects(w.ciDone(), /missing, replaced or from a different source/);
  assert.equal(pendingReads, 2);
  bothRevoked(w);
  assert.equal(w.did('nativeMerge').length, 0);
});

test('QA revocation while waiting for App success visibility is rechecked before legacy success', async () => {
  const w = appStatusWorld();
  let hidden = false;
  w.combinedStatusView = rows => {
    if (!hidden && rows.find(s => s.context === appStatus.APP_STATUS)?.state === 'success') {
      hidden = true;
      w.reviews[0].state = 'DISMISSED';
      return [];
    }
    return rows;
  };
  await w.ciDone();
  assert.ok(hidden);
  bothRevoked(w);
  assert.equal(w.did('status').some(([, args]) => args.state === 'success'), false);
  assert.equal(w.did('nativeMerge').length, 0);
});

for (const phase of ['finishSuccess', 'verifySuccess']) {
  test(`later ${phase} readback does not retry a missing previously visible receipt`, async () => {
    const w = appStatusWorld();
    const publisher = appStatus({github: w.github, appGithub: w.prGithub, owner: 'o', repo: 'r',
      enabled: true, appId: appStatus.APP_ID, installationId: appStatus.INSTALLATION_ID});
    const receipt = await publisher.prepareSuccess(HEAD);
    let reads = 0;
    w.combinedStatusView = () => {reads++; return [];};
    await assert.rejects(publisher[phase](HEAD, receipt), /missing, replaced or from a different source/);
    assert.equal(reads, 1);
    assert.equal(w.did('status').length, 0);
  });
}

test('App automerge output records the actual protected merge without another API call', async () => {
  const w = appStatusWorld();
  await w.ciDone();
  const result = JSON.parse(w.outputs['automerge-results']).at(-1);
  assert.equal(result.head.sha, HEAD);
  assert.equal(result.outcome, 'success');
  assert.equal(w.did('nativeMerge').length, 1);
  assert.equal(w.calls.at(-1)[0], 'nativeMerge');
});

test('App automerge waiting is neutral and never claims a merge happened', async () => {
  const w = appStatusWorld({runs: [], checks: []});
  await w.fire('workflow_dispatch', {inputs: {pull_request_number: '7'}});
  assert.equal(JSON.parse(w.outputs['automerge-results']).at(-1).outcome, 'neutral');
  assert.equal(w.did('nativeMerge').length, 0);
});

test('controller errors produce a failed App automerge check', async () => {
  const w = appStatusWorld();
  w.github.rest.actions.getWorkflow = async () => {throw new Error('CI API unavailable');};
  await assert.rejects(w.fire('workflow_dispatch', {inputs: {pull_request_number: '7'}}));
  assert.equal(JSON.parse(w.outputs['automerge-results']).at(-1).outcome, 'failure');
  assert.equal(w.did('nativeMerge').length, 0);
});

for (const flag of [undefined, false]) {
  test('App status is opt-in; disabled value ' + flag + ' retains the Actions gate only', async () => {
    const w = appStatusWorld({appQaStatus: flag, appId: undefined, appInstallationId: undefined});
    w.prGithub.rest.repos.createCommitStatus = () => assert.fail('disabled App status wrote');
    await w.ciDone();
    assert.equal(w.did('app-status').length, 0);
    assert.equal(w.did('statuses').length, 0);
    assert.equal(lastStatus(w, appStatus.STATUS).state, 'success');
    assert.equal(lastStatus(w, appStatus.STATUS).creator.id, 41898282);
  });
}

for (const [name, change] of Object.entries({
  'wrong App': w => {w.appId = 15368;},
  'wrong installation': w => {w.appInstallationId = 1;},
  'missing App': w => {w.prGithub = undefined;},
  'Actions client substituted for App': w => {w.prGithub = w.github;},
  'missing status capability': w => {delete w.prGithub.rest.repos.createCommitStatus;},
  'nonboolean flag': w => {w.appQaStatus = 'true';},
})) {
  test('App status configuration rejects ' + name + ' before writes', async () => {
    const w = appStatusWorld(); change(w);
    await assert.rejects(w.ciDone(), /Gesher GitHub App|verified App|explicit boolean/);
    assert.deepEqual(w.calls, []);
  });
}

test('verified App success precedes the unchanged Actions gate and is read back', async () => {
  const w = appStatusWorld({approved: false});
  await w.labeled();
  bothStates(w, 'success');
  assert.equal(w.did('app-approve').length, 1);
  assert.equal(w.did('approve').length, 0);
  assert.deepEqual(lastStatus(w, appStatus.APP_STATUS).creator, APP_BOT);
  assert.equal(lastStatus(w, appStatus.STATUS).creator.id, 41898282);
  const writes = w.calls.filter(([name]) => ['status', 'app-status'].includes(name));
  assert.deepEqual(writes.map(([name, a]) => [name, a.context, a.state]), [
    ['app-status', appStatus.APP_STATUS, 'pending'], ['status', appStatus.STATUS, 'pending'],
    ['app-status', appStatus.APP_STATUS, 'success'], ['status', appStatus.STATUS, 'success'],
  ]);
  assert.ok(writes.every(([, a]) => a.sha === HEAD && a.owner === 'o' && a.repo === 'r'));
  assert.ok(w.did('statuses').length >= 3);
  assert.equal(w.did('nativeMerge')[0][1].head, HEAD);
  assert.equal(w.did('nativeWait').length, 0);
  assert.equal(w.did('merge').length, 0);
});

for (const [name, change] of Object.entries({
  missing: w => {w.runs = [];},
  pending: w => {w.runs[0].status = 'in_progress'; w.runs[0].conclusion = null;},
  'approval required': w => {w.runs[0].conclusion = 'action_required';},
  cancelled: w => {w.runs[0].conclusion = 'cancelled';},
  'wrong CI source': w => {w.runs[0].head_repository.id = 99;},
  'wrong check source': w => {w.checks[0].app.id = appStatus.APP_ID;},
  'missing aggregate check': w => {w.checks = [];},
  'wrong aggregate suite': w => {w.checks[0].check_suite.id = 99;},
})) {
  test('App shadow remains pending for ' + name + ' CI evidence', async () => {
    const w = appStatusWorld(); change(w); await w.ciDone();
    bothStates(w, 'pending');
    assert.equal(w.did('app-status').filter(([, a]) => a.state === 'success').length, 0);
  });
}

for (const [name, change] of Object.entries({
  'missing label': w => {w.pr.labels = [];},
  draft: w => {w.pr.draft = true;},
  'wrong base': w => {w.pr.base.ref = 'other';},
  'missing receipt': w => {w.reviews = [];},
  'dismissed receipt': w => {w.reviews[0].state = 'DISMISSED';},
  'edited receipt': w => {w.approvalNodeOverride = {lastEditedAt: T(40)};},
  'wrong receipt actor': w => {w.reviews[0].user = {...APP_BOT, id: 1};},
  'revoked permission': w => {w.permission = 'read';},
  'force push': w => {w.events.push({id: 60, event: 'head_ref_force_pushed', created_at: T(40)});},
})) {
  test('App shadow fails closed for ' + name, async () => {
    const w = appStatusWorld({nativeAutoMethod: 'SQUASH'}); change(w); await w.ciDone();
    bothRevoked(w);
    assert.equal(w.did('app-status').filter(([, a]) => a.state === 'success').length, 0);
    assert.equal(w.nativeAutoMethod, null);
  });
}

test('App status mirrors CI failure without changing guarded label removal or the failure receipt', async () => {
  const w = appStatusWorld({nativeAutoMethod: 'SQUASH'}); w.runs[0].conclusion = 'failure';
  await w.ciDone();
  bothRevoked(w);
  assert.equal(w.did('app-removeLabel').length, 1);
  assert.equal(w.did('app-comment').length, 1);
  assert.match(w.comments.at(-1).body, /"label":50,"run":100,"attempt":1/);
  assert.equal(w.nativeAutoMethod, null);
});

for (const [name, change] of Object.entries({
  missing: w => {w.statuses = w.statuses.filter(s => s.context !== appStatus.APP_STATUS);},
  pending: w => {lastStatus(w, appStatus.APP_STATUS).state = 'pending';},
  failed: w => {lastStatus(w, appStatus.APP_STATUS).state = 'failure';},
  'foreign source': w => {lastStatus(w, appStatus.APP_STATUS).creator.id = 41898282;},
  'wrong account type': w => {lastStatus(w, appStatus.APP_STATUS).creator.type = 'User';},
  'wrong head': w => {lastStatus(w, appStatus.APP_STATUS).url = 'https://api.github.com/repos/o/r/statuses/' + OTHER;},
  'replaced status': w => {w.statuses.unshift({...lastStatus(w, appStatus.APP_STATUS), id: w.nextStatusId++});},
})) {
  test('App success readback ' + name + ' cannot release the existing gate', async () => {
    const w = appStatusWorld({nativeAutoMethod: 'SQUASH'});
    let changed = false;
    w.hooks.statuses = () => {
      if (!changed && lastStatus(w, appStatus.APP_STATUS)?.state === 'success') {changed = true; change(w);}
    };
    await assert.rejects(w.ciDone(), /App QA status/);
    assert.ok(changed);
    assert.equal(w.did('status').filter(([, a]) => a.state === 'success').length, 0);
    bothRevoked(w);
    assert.equal(w.nativeAutoMethod, null);
  });
}

for (const [name, override] of Object.entries({
  'Actions writer': {creator: {login: 'github-actions[bot]', id: 41898282, type: 'Bot'}},
  'wrong context': {context: 'qa/something-else'},
  'wrong repository': {url: 'https://api.github.com/repos/other/r/statuses/' + HEAD},
  'invalid ID': {id: 0},
})) {
  test('App status response rejects ' + name + ' without an identity fallback', async () => {
    const w = appStatusWorld({nativeAutoMethod: 'SQUASH'});
    w.statusResponseOverride = {'app-status': override};
    await assert.rejects(w.ciDone(), /identity mismatch/);
    assert.equal(lastStatus(w, appStatus.STATUS).state, 'pending');
    assert.equal(w.did('status').filter(([, a]) => a.state === 'success').length, 0);
    assert.equal(w.nativeAutoMethod, null);
  });
}

test('missing App statuses permission revokes the legacy gate and cancels native waiting', async () => {
  const w = appStatusWorld({nativeAutoMethod: 'SQUASH'});
  w.statusErrors = {'app-status': new Error('statuses write permission denied')};
  await assert.rejects(w.ciDone(), /permission denied/);
  assert.equal(lastStatus(w, appStatus.STATUS).state, 'pending');
  assert.equal(w.did('app-status').at(-1)[1].state, 'pending');
  assert.equal(w.nativeAutoMethod, null);
});

test('a failing Actions credential still attempts to revoke the App status', async () => {
  const w = appStatusWorld({nativeAutoMethod: 'SQUASH'});
  w.statusErrors = {status: new Error('Actions statuses denied')};
  await assert.rejects(w.ciDone(), /Actions statuses denied/);
  assert.equal(lastStatus(w, appStatus.APP_STATUS).state, 'pending');
  assert.equal(w.did('status').at(-1)[1].state, 'pending');
  assert.equal(w.nativeAutoMethod, null);
});

for (const [name, revoke] of Object.entries({
  label: w => {w.pr.labels = [];},
  review: w => {w.reviews[0].state = 'DISMISSED';},
  permission: w => {w.permission = 'read';},
  'review edit': w => {w.approvalNodeOverride = {lastEditedAt: T(40)};},
})) {
  test('a ' + name + ' revocation during App success publication is rechecked', async () => {
    const w = appStatusWorld({nativeAutoMethod: 'SQUASH'});
    w.hooks['app-status'] = a => {if (a.state === 'success') revoke(w);};
    await w.ciDone();
    bothRevoked(w);
    assert.equal(w.did('status').filter(([, a]) => a.state === 'success').length, 0);
    assert.equal(w.nativeAutoMethod, null);
  });
}

test('a push during App publication never writes success to the new head', async () => {
  const w = appStatusWorld();
  w.hooks['app-status'] = a => {if (a.state === 'success') w.pr.head.sha = OTHER;};
  await w.ciDone();
  bothRevoked(w);
  assert.ok(w.calls.filter(([name]) => ['status', 'app-status'].includes(name)).every(([, a]) => a.sha === HEAD));
  assert.equal(w.did('status').filter(([, a]) => a.state === 'success').length, 0);
});

for (const conclusion of [null, 'failure']) {
  test('a new CI attempt during App publication restores ' + (conclusion ? 'failure' : 'pending'), async () => {
    const w = appStatusWorld();
    w.hooks['app-status'] = a => {
      if (a.state === 'success') Object.assign(w.runs[0], {run_attempt: 2,
        status: conclusion ? 'completed' : 'in_progress', conclusion});
    };
    await w.ciDone();
    conclusion ? bothRevoked(w) : bothStates(w, 'pending');
    assert.equal(w.did('status').filter(([, a]) => a.state === 'success').length, 0);
  });
}

test('a late CI failure cannot retain prepared App success when a rerun defeats label cleanup', async () => {
  const w = appStatusWorld();
  w.hooks['app-status'] = a => {if (a.state === 'success') w.runs[0].conclusion = 'failure';};
  w.hooks.runDetails = () => {
    if (w.did('runDetails').length === 4)
      Object.assign(w.runs[0], {run_attempt: 2, status: 'in_progress', conclusion: null});
  };
  await w.ciDone();
  bothRevoked(w);
  assert.equal(w.did('app-removeLabel').length, 0);
  assert.equal(w.did('status').filter(([, a]) => a.state === 'success').length, 0);
});

test('a replaced App status during final approval reads is checked again before legacy success', async () => {
  const w = appStatusWorld({nativeAutoMethod: 'SQUASH'});
  let replaced = false;
  w.hooks.approvalNode = () => {
    if (!replaced && lastStatus(w, appStatus.APP_STATUS)?.state === 'success') {
      replaced = true;
      w.statuses.unshift({...lastStatus(w, appStatus.APP_STATUS), id: w.nextStatusId++, state: 'pending'});
    }
  };
  await assert.rejects(w.ciDone(), /App QA status is missing, replaced/);
  bothRevoked(w);
  assert.equal(w.did('status').filter(([, a]) => a.state === 'success').length, 0);
  assert.equal(w.nativeAutoMethod, null);
});

test('App readback paginates unrelated status history rather than trusting a partial page', async () => {
  const w = appStatusWorld({statuses: Array.from({length: 120}, (_, i) => ({id: i + 1, context: 'unrelated/' + i}))});
  await w.ciDone();
  bothStates(w, 'success');
  assert.ok(w.did('statuses').some(([, a]) => a.page === 2));
});

test('combined status from another head cannot authorize App success', async () => {
  const w = appStatusWorld({nativeAutoMethod: 'SQUASH', statusReadbackHead: OTHER});
  await assert.rejects(w.ciDone(), /readback head mismatch/);
  bothRevoked(w);
  assert.equal(w.did('status').some(([, a]) => a.state === 'success'), false);
  assert.equal(w.nativeAutoMethod, null);
});

test('manual App reconciliation requires an existing receipt and cannot manufacture one', async () => {
  const w = appStatusWorld({approved: false});
  await w.fire('workflow_dispatch', {inputs: {pull_request_number: '7'}});
  bothRevoked(w);
  assert.equal(w.did('app-approve').length, 0);
  assert.equal(w.did('nativeWait').length, 0);
});

test('the App shadow accepts an author first label after opening', async () => {
  const w = appStatusWorld({approved: false});
  w.pr.user = {id: 42, login: 'maintainer'};
  await w.labeled();
  bothStates(w, 'success');
  assert.equal(w.did('app-approve').length, 1);
});

test('source repository changed during App publication cannot release either gate', async () => {
  const w = appStatusWorld();
  w.hooks['app-status'] = a => {if (a.state === 'success') w.pr.head.repo.id = 20;};
  await w.ciDone();
  bothRevoked(w);
  assert.equal(w.did('status').some(([, a]) => a.state === 'success'), false);
});

test('a CI metadata error after App success attempts both revocations and cancellation', async () => {
  const w = appStatusWorld({nativeAutoMethod: 'SQUASH'});
  w.hooks.runs = () => {
    if (lastStatus(w, appStatus.APP_STATUS)?.state === 'success') throw new Error('CI metadata unavailable');
  };
  await assert.rejects(w.ciDone(), /CI metadata unavailable/);
  bothRevoked(w);
  assert.equal(w.nativeAutoMethod, null);
});

test('fork review events do not write the App shadow with a read-only event token', async () => {
  const w = appStatusWorld();
  w.pr.head.repo.id = 20;
  await w.fire('pull_request_review', {action: 'edited', pull_request: w.pr});
  assert.deepEqual(w.calls, []);
});

// Route reads to a separate client and make the Actions client reject them.
function splitReads(w) {
  const reads = [];
  const actionsOnly = new Set(['createCommitStatus', 'getCombinedStatusForRef', 'createReview',
    'dismissReview', 'removeLabel', 'createComment']);
  const rest = {};
  for (const [ns, fns] of Object.entries(w.github.rest)) {
    rest[ns] = {};
    for (const [name, fn] of Object.entries(fns)) {
      rest[ns][name] = async (args) => { reads.push(name); return fn(args); };
      if (!actionsOnly.has(name)) fns[name] = async () => assert.fail('GITHUB_TOKEN used for ' + name);
    }
  }
  const graphql = w.github.graphql;
  w.readGithub = {rest, graphql: async (...args) => { reads.push('graphql'); return graphql(...args); }};
  w.github.graphql = async (query, args) => {
    // Without an App the Actions token is the merge credential, and the release
    // state is read with the credential that merges.
    if (!query.includes('mutation') && !query.includes('mergeStateStatus'))
      assert.fail('GITHUB_TOKEN used for a GraphQL read');
    return graphql(query, args);
  };
  return reads;
}

for (const appQaStatus of [false, true]) {
  test(`evidence reads use the read client; the required status stays on Actions (App status ${appQaStatus})`, async () => {
    const w = appStatusWorld({appQaStatus});
    const reads = splitReads(w);
    await w.ciDone();
    assert.equal(lastStatus(w, appStatus.STATUS)?.state, 'success');
    assert.ok(w.did('status').every(([, a]) => a.context === appStatus.STATUS));
    for (const name of ['listEvents', 'getCollaboratorPermissionLevel', 'listReviews',
      'listWorkflowRunsForRepo', 'listForRef', 'getWorkflowRun', 'graphql']) assert.ok(reads.includes(name), name);
  });
}

test('workflow_run reconciles the PRs GitHub names and lists open PRs only for forks', async () => {
  const w = world({repositoryId: 10});
  await w.fire('workflow_run', {workflow_run: {event: 'pull_request', head_sha: HEAD,
    head_repository: {id: 10}, pull_requests: [{number: 7, head: structuredClone(w.pr.head),
      base: structuredClone(w.pr.base)}]}});
  assert.equal(w.did('listPRs').length, 0);
  assert.equal(w.did('status').at(-1)[1].state, 'success');

  const stale = world({repositoryId: 10});
  // A PR named for a different head than the run is not reconciled.
  await stale.fire('workflow_run', {workflow_run: {event: 'pull_request', head_sha: HEAD,
    head_repository: {id: 10}, pull_requests: [{number: 7, head: {...structuredClone(stale.pr.head), sha: OTHER},
      base: structuredClone(stale.pr.base)}]}});
  assert.deepEqual(stale.calls, []);

  const fork = world({repositoryId: 10});
  fork.pr.head.repo.id = 20;
  for (const r of fork.runs) r.head_repository.id = 20;
  await fork.ciDone(HEAD, 20);
  assert.equal(fork.did('listPRs').length, 1);
  assert.equal(fork.did('status').at(-1)[1].state, 'success');
});

test('native waiting is cancelled from REST pull request state without a GraphQL read', async () => {
  const w = world({nativeAutoMethod: 'SQUASH'}); w.pr.labels = [];
  const graphql = w.github.graphql;
  w.github.graphql = async (query, args) => {
    if (!query.includes('mutation')) assert.fail('unexpected GraphQL read');
    return graphql(query, args);
  };
  await w.pushed();
  assert.equal(w.nativeAutoMethod, null);
  assert.equal(w.did('nativeCancel').length, 1);
});

for (const file of ['ci.yml', 'arm64-windows.yml']) {
  for (const [name, override] of Object.entries({
    disabled: {state: 'disabled_manually'},
    replaced: {id: 999},
    relocated: {path: '.github/workflows/retired.yml'},
  })) {
    test(`${file} workflow registration ${name} during App publication restores both pending gates`, async () => {
      const w = appStatusWorld();
      splitReads(w);
      let changed = false;
      w.hooks['app-status'] = args => {if (args.state === 'success') changed = true;};
      const getWorkflow = w.readGithub.rest.actions.getWorkflow;
      w.readGithub.rest.actions.getWorkflow = async args => {
        const result = await getWorkflow(args);
        return changed && args.workflow_id === file ?
          {...result, data: {...result.data, ...override}} : result;
      };
      await w.ciDone();
      assert.ok(changed, 'the registration changed after the prepared App success');
      bothStates(w, 'pending');
      assert.equal(w.did('status').some(([, args]) => args.state === 'success'), false);
      assert.equal(w.did('app-removeLabel').length, 0);
    });
  }
}

test('workflow registration refresh failure after App publication revokes both gates without a reader fallback', async () => {
  const w = appStatusWorld({nativeAutoMethod: 'SQUASH'});
  splitReads(w);
  let changed = false;
  w.hooks['app-status'] = args => {if (args.state === 'success') changed = true;};
  const getWorkflow = w.readGithub.rest.actions.getWorkflow;
  w.readGithub.rest.actions.getWorkflow = async args => {
    if (changed) throw Object.assign(new Error('workflow read permission revoked'), {status: 403});
    return getWorkflow(args);
  };
  await assert.rejects(w.ciDone(), /workflow read permission revoked/);
  assert.ok(changed);
  bothRevoked(w);
  assert.equal(w.did('status').some(([, args]) => args.state === 'success'), false);
  assert.equal(w.nativeAutoMethod, null);
});

const APP_RULE = {type: 'required_status_checks', parameters: {required_status_checks: [
  {context: 'ci-required', integration_id: 15368},
  {context: appStatus.APP_STATUS, integration_id: appStatus.APP_ID}]}};
const quotaError = () => Object.assign(new Error('API rate limit exceeded for installation'), {status: 403});

test('an App-only required gate avoids the legacy credential entirely', async () => {
  const w = appStatusWorld({rules: [APP_RULE]});
  w.statusErrors = {status: quotaError()};
  await w.ciDone();
  assert.equal(lastStatus(w, appStatus.APP_STATUS).state, 'success');
  assert.equal(lastStatus(w, appStatus.STATUS), undefined);
  assert.equal(w.did('status').length, 0);
  assert.equal(w.warnings.length, 0);
  assert.equal(w.did('rules').length, 1);
});

test('the live ruleset is read once to suppress duplicate legacy publication', async () => {
  const w = appStatusWorld({rules: [APP_RULE]});
  await w.ciDone();
  bothStates(w, 'success');
  assert.equal(w.did('rules').length, 1);
});

for (const [name, over, expected] of [
  ['success', {}, 'success'],
  ['waiting for CI', {runs: [], checks: []}, 'pending'],
  ['missing approval', {approved: false}, 'pending'],
]) {
  test(`App-only publication writes only the bot QA context for ${name}`, async () => {
    const w = appStatusWorld({rules: [APP_RULE], ...over});
    await w.fire('workflow_dispatch', {inputs: {pull_request_number: '7'}});
    assert.equal(lastStatus(w, appStatus.APP_STATUS).state, expected);
    assert.equal(w.did('status').length, 0);
    assert.equal(w.did('nativeMerge').length, expected === 'success' ? 1 : 0);
  });
}

for (const integration of [undefined, 15368, 999]) {
  test(`a legacy requirement from ${integration ?? 'any source'} retains dual publication across rule sets`, async () => {
    const w = appStatusWorld({rules: [APP_RULE, {type: 'required_status_checks', parameters: {
      required_status_checks: [{context: appStatus.STATUS, ...(integration ? {integration_id: integration} : {})}]}}]});
    await w.ciDone();
    bothStates(w, 'success');
    assert.ok(w.did('status').length > 0);
  });
}

test('App-only rules changing approval during mode detection cannot release the PR', async () => {
  const w = appStatusWorld({rules: [APP_RULE]});
  w.hooks.rules = () => {w.reviews[0].state = 'DISMISSED';};
  await w.ciDone();
  assert.equal(lastStatus(w, appStatus.APP_STATUS).state, 'pending');
  assert.equal(w.did('status').length, 0);
  assert.equal(w.did('nativeMerge').length, 0);
});

test('unreadable publication rules fail closed without falling back to legacy success', async () => {
  const w = appStatusWorld({rules: [APP_RULE], rulesError: new Error('rules unavailable')});
  await assert.rejects(w.ciDone(), /rules unavailable/);
  assert.equal(lastStatus(w, appStatus.APP_STATUS).state, 'pending');
  assert.equal(w.did('status').length, 0);
  assert.equal(w.did('nativeMerge').length, 0);
});

test('shadow deployments retain both statuses when the App is not the required source', async () => {
  const w = appStatusWorld({rules: [{type: 'required_status_checks', parameters: {
    required_status_checks: [{context: appStatus.APP_STATUS, integration_id: 999}]}}]});
  await w.ciDone();
  bothStates(w, 'success');
  assert.ok(w.did('status').length > 0);
});

for (const [name, rules] of Object.entries({
  'no App rule': [],
  'App context from another integration': [{type: 'required_status_checks', parameters: {
    required_status_checks: [{context: appStatus.APP_STATUS, integration_id: 15368}]}}],
  'another rule type': [{type: 'pull_request', parameters: {required_status_checks: [
    {context: appStatus.APP_STATUS, integration_id: appStatus.APP_ID}]}}],
})) {
  test(`legacy write failures stay fatal with ${name}`, async () => {
    const w = appStatusWorld({rules, nativeAutoMethod: 'SQUASH'});
    w.statusErrors = {status: quotaError()};
    await assert.rejects(w.ciDone(), /rate limit/);
    assert.notEqual(lastStatus(w, appStatus.APP_STATUS)?.state, 'success');
    assert.equal(w.nativeAutoMethod, null);
  });
}

test('legacy write failures stay fatal while the App status is off', async () => {
  const w = world({rules: [APP_RULE]});
  w.statusErrors = {status: quotaError()};
  await assert.rejects(w.ciDone(), /rate limit/);
  assert.equal(w.did('rules').length, 0);
});

test('an unreadable ruleset keeps a legacy failure fatal', async () => {
  const w = appStatusWorld({rules: [APP_RULE], nativeAutoMethod: 'SQUASH'});
  w.statusErrors = {status: quotaError()};
  w.rulesError = new Error('rules unavailable');
  await assert.rejects(w.ciDone(), /rules unavailable|rate limit/);
  assert.notEqual(lastStatus(w, appStatus.APP_STATUS)?.state, 'success');
});

test('the App status readback uses the read client', async () => {
  const w = appStatusWorld();
  const reads = [];
  const combined = w.github.rest.repos.getCombinedStatusForRef;
  w.readGithub = {rest: {...w.github.rest, repos: {...w.github.rest.repos,
    getCombinedStatusForRef: async args => { reads.push(args.ref); return combined(args); }}},
    graphql: w.github.graphql};
  w.github.rest.repos.getCombinedStatusForRef = async () => assert.fail('readback used GITHUB_TOKEN');
  await w.ciDone();
  bothStates(w, 'success');
  assert.ok(reads.length > 0);
});

function pendingGate(w, context = appStatus.STATUS) {
  w.statuses.unshift({id: w.nextStatusId++, context, state: 'pending',
    creator: {login: 'github-actions[bot]', id: 41898282, type: 'Bot'}});
}

test('schedule reconciles a labeled PR whose CI finished while its gate stayed pending', async () => {
  const w = world(); pendingGate(w);
  await w.sweep();
  assert.equal(lastStatus(w, appStatus.STATUS).state, 'success');
});

test('schedule reconciles a stuck PR after failed CI and removes its label', async () => {
  const w = world({nativeAutoMethod: 'SQUASH'}); pendingGate(w);
  w.runs[0].conclusion = 'failure';
  await w.sweep();
  assert.equal(w.did('removeLabel').length, 1);
  assert.equal(w.nativeAutoMethod, null);
});

test('schedule checks the App context when the App status is enabled', async () => {
  const w = appStatusWorld(); pendingGate(w, appStatus.APP_STATUS);
  await w.sweep();
  bothStates(w, 'success');
});

for (const [name, setup] of Object.entries({
  'CI still running': w => { pendingGate(w); w.runs[0].status = 'in_progress'; w.runs[0].conclusion = null; },
  'no automerge label': w => { pendingGate(w); w.pr.labels = []; },
  'a draft PR': w => { pendingGate(w); w.pr.draft = true; },
})) {
  test(`schedule leaves ${name} alone`, async () => {
    const w = world(); setup(w);
    await w.sweep();
    assert.equal(w.did('getPR').length, 0);
    assert.equal(w.did('status').length, 0);
  });
}

function seedSuccess(w, context = appStatus.APP_STATUS) {
  const creator = context === appStatus.APP_STATUS ? APP_BOT :
    {id: 41898282, login: 'github-actions[bot]', type: 'Bot'};
  const status = {id: w.nextStatusId++, context, state: 'success', creator: {...creator},
    url: 'https://api.github.com/repos/o/r/statuses/' + HEAD};
  w.statuses.unshift(status);
  return status;
}

for (const enabled of [false, true]) {
  test(`schedule retires old waiting and releases a valid green exact head (App ${enabled})`, async () => {
    const w = appStatusWorld({appQaStatus: enabled, nativeAutoMethod: 'SQUASH',
      nativePolicy: {contexts: [enabled ? appStatus.APP_STATUS : appStatus.STATUS]}});
    seedSuccess(w, enabled ? appStatus.APP_STATUS : appStatus.STATUS);
    await w.sweep();
    assert.ok(w.did('getPR').length > 0, 'current approval was rechecked');
    assert.ok(w.did('runs').length >= 2, 'current CI is rechecked before release');
    assert.equal(w.did('workflow').length, 2 * w.did('runs').length);
    assert.equal(w.did('runDetails').length, 2 * w.did('runs').length);
    assert.equal(w.did('nativeCancel').length, 1);
    assert.equal(w.did('nativeWait').length, 0);
    assert.equal(w.nativeAutoMethod, null);
    assert.equal(w.nativeMerges.length, 1);
    assert.equal(w.nativeMerges[0].stage, 'merge');
  });
}

for (const existing of [null, 'MERGE']) {
  test(`schedule recovers a valid green gate without native squash waiting (${existing})`, async () => {
    const w = nativeAppWorld([appStatus.APP_STATUS], {nativeAutoMethod: existing});
    seedSuccess(w);
    await w.sweep();
    assert.equal(w.nativeMerges.length, 1);
    assert.equal(w.nativeMerges[0].stage, 'merge');
    assert.equal(w.did('nativeMerge').length, 1);
    assert.equal(w.did('nativeWait').length, 0);
    bothStates(w, 'success');
  });
}

for (const [name, alter] of Object.entries({
  'foreign writer': status => {status.creator = {id: 123, login: 'unrelated-writer', type: 'User'};},
  'wrong bot login': status => {status.creator.login = 'other-app[bot]';},
  'wrong account type': status => {status.creator.type = 'User';},
  'another head URL': status => {status.url = 'https://api.github.com/repos/o/r/statuses/' + OTHER;},
  'another repository URL': status => {status.url = 'https://api.github.com/repos/elsewhere/r/statuses/' + HEAD;},
  'invalid status identity': status => {status.id = 0;},
})) {
  test(`schedule repairs a green context with ${name}`, async () => {
    const w = appStatusWorld();
    alter(seedSuccess(w));
    await w.sweep();
    assert.ok(w.did('getPR').length > 0);
    assert.ok(w.did('app-status').length > 0);
    bothStates(w, 'success');
    assert.deepEqual(lastStatus(w, appStatus.APP_STATUS).creator, APP_BOT);
  });
}

for (const state of ['failure', 'pending']) {
  test(`schedule invalidates a trusted green gate after same-head CI becomes ${state}`, async () => {
    const w = appStatusWorld({nativeAutoMethod: 'SQUASH'});
    seedSuccess(w);
    Object.assign(w.runs[0], {run_attempt: 2,
      status: state === 'pending' ? 'in_progress' : 'completed',
      conclusion: state === 'pending' ? null : 'failure'});
    await w.sweep();
    // Both a failed and an unfinished CI attempt leave the gate waiting.
    state === 'failure' ? bothRevoked(w) : bothStates(w, 'pending');
    assert.equal(w.nativeAutoMethod, null);
    assert.equal(w.did('app-removeLabel').length, state === 'failure' ? 1 : 0);
  });
}

for (const [name, revoke] of Object.entries({
  review: w => {w.reviews[0].state = 'DISMISSED';},
  permission: w => {w.permission = 'read';},
})) {
  test(`schedule does not keep a green gate after ${name} revocation`, async () => {
    const w = nativeAppWorld([appStatus.APP_STATUS], {nativeAutoMethod: 'SQUASH'});
    seedSuccess(w); revoke(w);
    await w.sweep();
    bothRevoked(w);
    assert.equal(w.nativeAutoMethod, null);
    assert.equal(w.nativeMerges.length, 0);
  });
}

function nativeAppWorld(contexts, over = {}) {
  const rules = [{type: 'required_status_checks', parameters: {required_status_checks:
    contexts.map(context => ({context, integration_id:
      context === appStatus.APP_STATUS ? appStatus.APP_ID : 15368}))}}];
  const w = appStatusWorld({nativePolicy: {contexts}, rules, ...over});
  // An unrelated native approval keeps GitHub's ordinary one-review rule met
  // when a test dismisses the controller's specific exact-head receipt.
  w.reviews.push({id: 901, node_id: 'PRR_GENERAL', user: {id: 77, login: 'other-maintainer'},
    state: 'APPROVED', commit_id: HEAD, submitted_at: T(25), body: 'General review'});
  return w;
}

for (const contexts of [[appStatus.STATUS], [appStatus.APP_STATUS], [appStatus.APP_STATUS, appStatus.STATUS]]) {
  for (const existing of [null, 'SQUASH', 'MERGE']) {
    test(`native policy consumes success only at final protected release (${contexts.length} gates, existing ${existing})`, async () => {
      const w = nativeAppWorld(contexts, {nativeAutoMethod: existing});
      await w.ciDone();
      assert.equal(w.pr.state, 'closed');
      assert.equal(w.nativeMerges.length, 1);
      assert.equal(w.nativeMerges[0].stage, 'merge');
      assert.equal(w.did('nativeMerge').length, 1);
      assert.equal(w.did('nativeWait').length, 0);
      assert.equal(w.did('nativeCancel').length, existing ? 1 : 0);
      assert.equal(w.calls.at(-1)[0], 'nativeMerge', 'no required evidence is read after release');
      bothStates(w, 'success');
    });
  }
  for (const [name, revoke] of Object.entries({
    label: w => {w.pr.labels = [];},
    receipt: w => {w.reviews[0].state = 'DISMISSED';},
    permission: w => {w.permission = 'read';},
    head: w => {w.pr.head.sha = OTHER;},
    draft: w => {w.pr.draft = true;},
    'CI failure': w => {w.runs[0].conclusion = 'failure';},
    'CI rerun': w => {Object.assign(w.runs[0], {run_attempt: 2, status: 'in_progress', conclusion: null});},
    'workflow disabled': w => {w.workflowOverride = {state: 'disabled_manually'};},
  })) {
    const publications = contexts.includes(appStatus.APP_STATUS) && !contexts.includes(appStatus.STATUS) ?
      [appStatus.APP_STATUS] : [appStatus.APP_STATUS, appStatus.STATUS];
    for (const publication of publications) {
      test(`native policy blocks ${name} at ${publication} publication (${contexts.length} gates)`, async () => {
        const w = nativeAppWorld(contexts, {nativeAutoMethod: 'SQUASH'});
        let changed = false;
        w.nativePolicyHook = (stage, args) => {
          if (!changed && stage === 'status' && args.context === publication && args.state === 'success') {
            changed = true; revoke(w);
          }
        };
        await w.ciDone();
        assert.ok(changed);
        assert.equal(w.nativeMerges.length, 0);
        assert.equal(w.pr.state, 'open');
        assert.equal(w.nativeAutoMethod, null);
        assert.equal(w.did('nativeWait').length, 0);
        assert.notEqual(lastStatus(w, appStatus.APP_STATUS)?.state, 'success');
      });
    }
  }
}

for (const failure of ['rejected', 'unconfirmed']) {
  test(`App mode publishes no success when native disarming is ${failure}`, async () => {
    const w = nativeAppWorld([appStatus.APP_STATUS], {nativeAutoMethod: 'SQUASH'});
    if (failure === 'rejected') w.hooks.nativeCancel = () => {throw new Error('cancel denied');};
    else w.nativeCancelNoop = true;
    await assert.rejects(w.ciDone(), /cancel denied|remained armed/);
    assert.equal(w.nativeMerges.length, 0);
    assert.equal(w.did('app-status').some(([, a]) => a.state === 'success'), false);
    bothRevoked(w);
  });
  test(`App mode revokes an old green gate when native disarming is ${failure}`, async () => {
    const w = nativeAppWorld([appStatus.APP_STATUS], {nativeAutoMethod: 'SQUASH'});
    seedSuccess(w);
    if (failure === 'rejected') w.hooks.nativeCancel = () => {throw new Error('cancel denied');};
    else w.nativeCancelNoop = true;
    await assert.rejects(w.ciDone(), /cancel denied|remained armed/);
    assert.equal(w.nativeMerges.length, 0);
    assert.equal(w.did('app-status').some(([, a]) => a.state === 'success'), false);
    bothRevoked(w);
  });
}

test('App mode disarms an old green request before any publication', async () => {
  const w = nativeAppWorld([appStatus.APP_STATUS], {nativeAutoMethod: 'SQUASH'});
  seedSuccess(w);
  await w.ciDone();
  assert.equal(w.nativeMerges.length, 1);
  assert.equal(w.nativeMerges[0].stage, 'merge');
  assert.ok(w.calls.findIndex(([name]) => name === 'nativeCancel') <
    w.calls.findIndex(([name]) => name === 'app-status'));
});

test('App label handling disarms before a new approval can consume an old green gate', async () => {
  const w = appStatusWorld({nativeAutoMethod: 'SQUASH', approved: false});
  seedSuccess(w);
  await w.labeled();
  assert.equal(w.did('app-approve').length, 1);
  assert.equal(w.nativeMerges.length, 1);
  assert.equal(w.nativeMerges[0].stage, 'merge');
  assert.ok(w.calls.findIndex(([name]) => name === 'nativeCancel') <
    w.calls.findIndex(([name]) => name === 'app-approve'));
});

test('App label handling cannot create approval after unconfirmed native cancellation', async () => {
  const w = nativeAppWorld([appStatus.APP_STATUS], {nativeAutoMethod: 'SQUASH', nativeCancelNoop: true, approved: false});
  seedSuccess(w);
  await assert.rejects(w.labeled(), /remained armed/);
  assert.equal(w.did('app-approve').length, 0);
  assert.equal(w.nativeMerges.length, 0);
  bothRevoked(w);
});

test('App mode leaves native waiting off while required CI is pending', async () => {
  const w = nativeAppWorld([appStatus.APP_STATUS], {nativeAutoMethod: 'SQUASH'});
  Object.assign(w.runs[0], {status: 'in_progress', conclusion: null});
  await w.ciDone();
  bothStates(w, 'pending');
  assert.equal(w.nativeAutoMethod, null);
  assert.equal(w.did('nativeWait').length, 0);
});

test('App mode revokes both statuses if final native release fails', async () => {
  const w = nativeAppWorld([appStatus.APP_STATUS]);
  w.hooks.nativeMerge = () => {throw new Error('native release denied');};
  await assert.rejects(w.ciDone(), /native release denied/);
  assert.equal(w.nativeMerges.length, 0);
  assert.equal(w.nativeAutoMethod, null);
  bothRevoked(w);
});

for (const source of ['schedule', 'bulk manual', 'fork CI']) {
  test(`App ${source} enqueues a per-PR job without publishing or arming`, async () => {
    const w = nativeAppWorld([appStatus.APP_STATUS]);
    pendingGate(w, appStatus.APP_STATUS);
    if (source === 'schedule') await w.fire('schedule', {});
    else if (source === 'bulk manual') await w.fire('workflow_dispatch', {inputs: {}});
    else await w.fire('workflow_run', {workflow_run: {
      event: 'pull_request', head_sha: HEAD, head_repository: {id: w.pr.head.repo.id},
    }});
    assert.deepEqual(w.dispatches, [{action: 'gesher-automerge-reconcile',
      // Only CI completion starts a release retry chain.
      client_payload: {pull_request_number: 7, head_sha: HEAD,
        ...(source === 'fork CI' ? {release_retry: 0} : {})}}]);
    for (const action of ['status', 'app-status', 'nativeWait', 'nativeCancel', 'app-approve'])
      assert.equal(w.did(action).length, 0);
    await w.drainDispatches();
    assert.equal(w.nativeMerges.length, 1);
    assert.equal(w.nativeMerges[0].stage, 'merge');
  });
}

test('named App CI completion reconciles directly in its existing PR queue', async () => {
  const w = nativeAppWorld([appStatus.APP_STATUS], {repositoryId: 10});
  await w.fire('workflow_run', {workflow_run: {event: 'pull_request', head_sha: HEAD,
    head_repository: {id: 10}, pull_requests: [structuredClone(w.pr)]}});
  assert.equal(w.did('listPRs').length, 0);
  assert.equal(w.did('app-dispatch').length, 0);
  assert.equal(w.nativeMerges.length, 1);
});

test('App CI routes another named PR to its own queue instead of the first PR queue', async () => {
  const w = nativeAppWorld([appStatus.APP_STATUS], {repositoryId: 10});
  const other = structuredClone(w.pr); other.number = 8; other.head.sha = OTHER;
  await w.fire('workflow_run', {workflow_run: {event: 'pull_request', head_sha: HEAD,
    head_repository: {id: 10}, pull_requests: [other, structuredClone(w.pr)]}});
  assert.equal(w.did('app-status').length, 0);
  assert.equal(w.did('nativeWait').length, 0);
  assert.equal(w.dispatches[0].client_payload.pull_request_number, 7);
  await w.drainDispatches();
  assert.equal(w.nativeMerges.length, 1);
});

for (const payload of [null, {}, {pull_request_number: '7', head_sha: HEAD},
  {pull_request_number: -1, head_sha: HEAD}, {pull_request_number: 7, head_sha: 'bad'}]) {
  test(`invalid per-PR dispatch cannot perform writes: ${JSON.stringify(payload)}`, async () => {
    const w = appStatusWorld();
    await assert.rejects(w.fire('repository_dispatch', {action: 'gesher-automerge-reconcile',
      client_payload: payload}), /Invalid queued PR reconciliation/);
    assert.deepEqual(w.calls, []);
  });
}

test('a queued reconciliation is bound to its observed head', async () => {
  const w = appStatusWorld(); pendingGate(w, appStatus.APP_STATUS);
  await w.fire('schedule', {});
  w.pr.head.sha = OTHER;
  await w.drainDispatches();
  for (const action of ['status', 'app-status', 'nativeWait', 'nativeCancel', 'app-approve'])
    assert.equal(w.did(action).length, 0);
});

test('schedule recovers a dispatch lost to queue overflow without inventing approval', async () => {
  const w = appStatusWorld({approved: false}); pendingGate(w, appStatus.APP_STATUS);
  await w.fire('schedule', {});
  assert.equal(w.dispatches.length, 1);
  w.dispatches = []; // GitHub may reject an arrival after 100 waiting jobs.
  await w.fire('schedule', {});
  assert.equal(w.dispatches.length, 1);
  await w.drainDispatches();
  bothRevoked(w);
  assert.equal(w.nativeMerges.length, 0);
  assert.equal(w.did('app-approve').length, 0);
});

test('schedule revokes a green armed PR after a missed unlabel event', async () => {
  const w = nativeAppWorld([appStatus.APP_STATUS], {nativeAutoMethod: 'SQUASH'});
  seedSuccess(w); w.pr.labels = [];
  await w.fire('schedule', {});
  assert.equal(w.dispatches.length, 1);
  assert.equal(w.did('runs').length, 0, 'unlabeled native waiting needs no CI lookup');
  assert.equal(w.did('app-status').length, 0);
  await w.drainDispatches();
  bothRevoked(w);
  assert.equal(w.nativeMerges.length, 0);
  assert.equal(w.nativeAutoMethod, null);
});

test('schedule revokes an unlabeled leftover App success even without native waiting', async () => {
  const w = appStatusWorld(); seedSuccess(w); w.pr.labels = [];
  await w.fire('schedule', {});
  assert.equal(w.dispatches.length, 1);
  assert.equal(w.did('statuses').length, 1);
  assert.equal(w.did('runs').length, 0);
  await w.drainDispatches();
  bothRevoked(w);
  assert.equal(w.nativeMerges.length, 0);
});

test('schedule only reads the current context for an unlabeled PR with no stale gate', async () => {
  const w = appStatusWorld(); w.pr.labels = [];
  await w.sweep();
  assert.equal(w.did('statuses').length, 1);
  assert.equal(w.did('runs').length, 0);
  assert.equal(w.did('getPR').length, 0);
  assert.equal(w.did('app-dispatch').length, 0);
  assert.equal(w.did('app-status').length, 0);
});

test('a queued unlabel hint preserves a newer fully approved label application', async () => {
  const w = appStatusWorld({nativeAutoMethod: 'SQUASH'}); seedSuccess(w); w.pr.labels = [];
  await w.fire('schedule', {});
  w.events.push({id: 60, event: 'unlabeled', label: {name: 'automerge'}, created_at: T(39),
    actor: {id: 42, login: 'maintainer'}},
    {id: 61, event: 'labeled', label: {name: 'automerge'}, created_at: T(40),
      actor: {id: 42, login: 'maintainer'}});
  w.pr.labels = [{name: 'automerge'}]; w.seedApproval();
  await w.drainDispatches();
  bothStates(w, 'success');
  assert.equal(w.did('app-removeLabel').length, 0);
  assert.equal(w.nativeMerges.length, 1);
});

test('schedule isolates failed dispatch admission from another PR', async () => {
  const w = appStatusWorld(); pendingGate(w, appStatus.APP_STATUS);
  const other = structuredClone(w.pr); other.number = 8; other.node_id = 'PR_8';
  const list = w.github.rest.pulls.list;
  w.github.rest.pulls.list = async args => {
    const res = await list(args); res.data = [other, ...res.data]; return res;
  };
  w.hooks['app-dispatch'] = args => {
    if (args.client_payload.pull_request_number === 8) throw new Error('PR 8 dispatch rejected');
  };
  await w.fire('schedule', {});
  assert.ok(w.warnings.some(s => s.startsWith('#8: PR 8 dispatch rejected')));
  assert.equal(w.dispatches.length, 1);
  assert.equal(w.dispatches[0].client_payload.pull_request_number, 7);
  await w.drainDispatches();
  assert.equal(w.nativeMerges.length, 1);
});

test('schedule isolates a failing PR from the rest', async () => {
  const w = world(); pendingGate(w);
  const other = structuredClone(w.pr); other.number = 8; other.node_id = 'PR_8';
  const list = w.github.rest.pulls.list;
  w.github.rest.pulls.list = async args => {
    const res = await list(args); res.data = [other, ...res.data]; return res;
  };
  const getPR = w.github.rest.pulls.get;
  w.github.rest.pulls.get = async args => {
    if (args.pull_number === 8) throw new Error('PR 8 unavailable'); return getPR(args);
  };
  await w.sweep();
  assert.ok(w.warnings.some(s => s.startsWith('#8: PR 8 unavailable')));
  assert.equal(lastStatus(w, appStatus.STATUS).state, 'success');
});

test('a schedule payload without a repository still requires the Gesher App', async () => {
  const w = world({envRepositoryId: 1426153186}); w.noRepositoryPayload = true;
  await assert.rejects(w.sweep(), /Gesher GitHub App is required/);
  assert.deepEqual(w.calls, []);
});

test('schedule rechecks a failure gate after a transient error and releases a valid PR', async () => {
  const w = appStatusWorld();
  w.statuses.unshift({id: w.nextStatusId++, context: appStatus.APP_STATUS, state: 'failure'});
  await w.sweep();
  bothStates(w, 'success');
});

test('schedule keeps an invalid label failed', async () => {
  const w = world({approved: false}); w.permission = 'read';
  w.statuses.unshift({id: w.nextStatusId++, context: appStatus.STATUS, state: 'failure'});
  await w.sweep();
  assert.equal(lastStatus(w, appStatus.STATUS).state, 'pending');
  assert.equal(w.did('approve').length, 0);
});

test('with the App status off the schedule reads the legacy gate with the Actions token', async () => {
  const w = world(); pendingGate(w);
  const reads = splitReads(w);
  w.readGithub.rest.repos.getCombinedStatusForRef = async () => assert.fail('read token has no statuses access');
  await w.sweep();
  assert.equal(lastStatus(w, appStatus.STATUS).state, 'success');
  assert.ok(reads.includes('list'));
});

// Included by the existing CI and runner-probe entrypoint.
require('./automerge-release-cases.js');
require('./automerge-exact-release-cases.js');

for (const appQaStatus of [false, true]) {
  const make = over => appQaStatus ? appStatusWorld(over) : world(over);
  const writes = w => w.calls.filter(([name]) =>
    ['status', 'app-status', 'app-dispatch', 'nativeCancel', 'nativeWait', 'nativeMerge'].includes(name));
  test(`CI completion for an unlabeled PR without a green QA context writes nothing (App status ${appQaStatus})`, async () => {
    const w = make();
    w.pr.labels = [];
    w.statuses.unshift({id: w.nextStatusId++, context: appStatus.STATUS, state: 'failure'});
    await w.ciDone();
    assert.deepEqual(writes(w), []);
    assert.equal(w.did('getPR').length, 1);
    assert.equal(w.did('statuses').length, 1);
  });
  for (const context of [appStatus.STATUS, appStatus.APP_STATUS]) {
    test(`a leftover green ${context} on an unlabeled PR still takes the revocation path (App status ${appQaStatus})`, async () => {
      const w = make();
      w.pr.labels = [];
      w.statuses.unshift({id: w.nextStatusId++, context, state: 'success'});
      await w.ciDone();
      assert.equal(lastStatus(w, appStatus.STATUS)?.state, 'pending');
      if (appQaStatus) assert.equal(lastStatus(w, appStatus.APP_STATUS)?.state, 'pending');
    });
  }
  test(`armed native waiting on an unlabeled PR is still cancelled after CI (App status ${appQaStatus})`, async () => {
    const w = make({nativeAutoMethod: 'SQUASH'});
    w.pr.labels = [];
    await w.ciDone();
    assert.equal(w.did('nativeCancel').length, 1);
    assert.equal(lastStatus(w, appStatus.STATUS)?.state, 'pending');
  });
}
