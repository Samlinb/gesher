'use strict';

const fs = require('fs');
const path = require('path');
const { APP_SLUG, isReceiptBot } = require('./merge-approval.js');

const CLA_PHRASE = 'I have read the CLA Document and I hereby sign the CLA';
const BOT_MARKER = '<!-- gesher-cla-bot -->';
const SIGNATURES_PATH = '.github/cla/signatures.json';
const STATUS_CONTEXT = 'CLA';

function readSignatures(workspaceRoot) {
  const fullPath = path.join(workspaceRoot, SIGNATURES_PATH);
  if (!fs.existsSync(fullPath)) {
    return { signed: [] };
  }
  const data = JSON.parse(fs.readFileSync(fullPath, 'utf8'));
  if (!Array.isArray(data.signed)) {
    return { signed: [] };
  }
  return data;
}

function isSigned(signatures, login) {
  const target = String(login || '').toLowerCase();
  return signatures.signed.some(
    (entry) => String(entry.login || '').toLowerCase() === target,
  );
}

function isBotLogin(login, userType) {
  if (userType === 'Bot') return true;
  return String(login || '').toLowerCase().endsWith('[bot]');
}

function buildRequestComment(login, repoFullName) {
  const claUrl = `https://github.com/${repoFullName}/blob/main/.github/cla/CLA.md`;
  return [
    BOT_MARKER,
    `Hi @${login}, thank you for your contribution!`,
    '',
    `Before we can merge this PR, every contributor must sign the [Contributor License Agreement (CLA)](${claUrl}) once.`,
    '',
    'To sign, please post a comment on this PR with the exact text:',
    '',
    '```text',
    CLA_PHRASE,
    '```',
  ].join('\n');
}

async function setClaStatus({ github, owner, repo, sha, state, description, writer }) {
  if (!sha) return;
  description = description.slice(0, 140);
  // GitHub caps each SHA/context at 1000 statuses. A scheduled reconciliation
  // must not consume another receipt when its result is unchanged. The full
  // status listing includes creator, which the combined-status view omits.
  // Read only its newest page; if CLA has fallen outside that bounded window,
  // conservatively publish a new authenticated receipt instead of scanning history.
  const { data: statuses } = await github.rest.repos.listCommitStatusesForRef({
    owner, repo, ref: sha, per_page: 100, page: 1,
    headers: { 'cache-control': 'no-cache' },
  });
  if (!Array.isArray(statuses) || statuses.length > 100) throw new Error('Invalid commit status listing');
  // The API returns newest first. Never fall back to an older trusted receipt
  // when a different writer has replaced this context.
  const latest = statuses.find((s) => String(s.context || '').toLowerCase() === STATUS_CONTEXT.toLowerCase());
  if (latest && Number.isSafeInteger(latest.id) && latest.id > 0
      && latest.state === state && latest.description === description
      && latest.url === `https://api.github.com/repos/${owner}/${repo}/statuses/${sha}`
      && latest.creator?.login === writer && isReceiptBot(latest.creator)) return;
  await github.rest.repos.createCommitStatus({
    owner,
    repo,
    sha,
    state,
    context: STATUS_CONTEXT,
    description,
  });
}

async function findExistingBotComment({ github, owner, repo, issueNumber }) {
  const comments = await github.paginate(github.rest.issues.listComments, {
    owner,
    repo,
    issue_number: issueNumber,
    per_page: 100,
  });
  return comments.find((c) => isReceiptBot(c.user)
    && typeof c.body === 'string' && c.body.includes(BOT_MARKER));
}

async function recordSignatureOnDefaultBranch({
  github,
  owner,
  repo,
  defaultBranch,
  login,
  prNumber,
}) {
  const fileRes = await github.rest.repos.getContent({
    owner,
    repo,
    path: SIGNATURES_PATH,
    ref: defaultBranch,
  });
  const currentContent = Buffer.from(fileRes.data.content, 'base64').toString('utf8');
  const data = JSON.parse(currentContent);
  if (!Array.isArray(data.signed)) data.signed = [];
  if (isSigned(data, login)) return false;

  data.signed.push({
    login,
    pr: prNumber,
    signed_at: new Date().toISOString(),
  });
  const updatedContent = `${JSON.stringify(data, null, 2)}\n`;
  await github.rest.repos.createOrUpdateFileContents({
    owner,
    repo,
    path: SIGNATURES_PATH,
    branch: defaultBranch,
    message: `chore(cla): record CLA signature for @${login} (#${prNumber})`,
    content: Buffer.from(updatedContent, 'utf8').toString('base64'),
    sha: fileRes.data.sha,
  });
  return true;
}

async function openPullRequests(github, owner, repo) {
  return github.paginate(github.rest.pulls.list, {
    owner, repo, state: 'open', per_page: 100,
  });
}

function pullNumber(value) {
  const text = String(value == null ? '' : value).trim();
  if (!/^[1-9][0-9]*$/.test(text) || !Number.isSafeInteger(Number(text))) {
    throw new Error('Expected a positive pull request number');
  }
  return Number(text);
}

async function reconcilePullRequest({
  github, owner, repo, number, signatures, workflowRun, acknowledge, writer,
}) {
  // Event payloads and queued runs can be stale. Always use the live PR author,
  // state and head before publishing a result or a reminder.
  const { data: pr } = await github.rest.pulls.get({
    owner, repo, pull_number: number,
  });
  if (pr.state !== 'open' || pr.draft) return;
  const author = pr.user && pr.user.login;
  if (!author || !pr.head || !pr.head.sha) throw new Error('Incomplete live pull request identity');
  if (workflowRun && (pr.head.sha !== workflowRun.head_sha
      || (workflowRun.head_repository && workflowRun.head_repository.full_name
          && (pr.head.repo?.full_name || '').toLowerCase()
              !== workflowRun.head_repository.full_name.toLowerCase()))) return;
  const bot = isBotLogin(author, pr.user.type);
  const signed = bot || isSigned(signatures, author);
  await setClaStatus({
    github, owner, repo, sha: pr.head.sha, writer,
    state: signed ? 'success' : 'failure',
    description: bot ? 'Bot PRs do not require a CLA signature'
      : signed ? `CLA signed by @${author}` : `@${author} has not signed the CLA yet`,
  });
  if (bot) return;

  const existing = await findExistingBotComment({ github, owner, repo, issueNumber: number });
  const body = signed
    ? `${BOT_MARKER}\nThank you @${author}, your CLA signature has been recorded.`
    : buildRequestComment(author, `${owner}/${repo}`);
  if (existing && existing.body !== body) {
    await github.rest.issues.updateComment({ owner, repo, comment_id: existing.id, body });
  } else if (!existing && (!signed || acknowledge === number)) {
    await github.rest.issues.createComment({ owner, repo, issue_number: number, body });
  }
}

async function run({ github, context, core, appSlug = '' }) {
  const { owner, repo } = context.repo;
  // Supplied only by the trusted workflow's token-creation output, never by a
  // PR payload or dispatch input. The existing receipt helper pins bot IDs.
  if (appSlug && appSlug !== APP_SLUG) throw new Error('Unexpected GitHub App for CLA updates');
  const writer = appSlug ? `${appSlug}[bot]` : 'github-actions[bot]';
  const workspaceRoot = process.env.GITHUB_WORKSPACE || process.cwd();
  const defaultBranch =
    (context.payload.repository && context.payload.repository.default_branch) || 'main';
  const signatures = readSignatures(workspaceRoot);
  let numbers = [];
  let workflowRun;
  let acknowledge;

  if (context.eventName === 'issue_comment') {
    const issue = context.payload.issue;
    const comment = context.payload.comment;
    if (!issue || !issue.pull_request || !comment) {
      core.info('Comment is not on a pull request; skipping.');
      return;
    }
    const commenter = comment.user && comment.user.login;
    if (!commenter || isBotLogin(commenter, comment.user.type)) return;
    const number = pullNumber(issue.number);
    const { data: pr } = await github.rest.pulls.get({ owner, repo, pull_number: number });
    if (pr.state !== 'open' || pr.draft) return;
    numbers = [number];

    // A normal human comment can request a fresh check, but only this exact
    // explicit statement records that commenter's own signature.
    if (String(comment.body || '').trim() === CLA_PHRASE) {
      await recordSignatureOnDefaultBranch({
        github, owner, repo, defaultBranch, login: commenter, prNumber: number,
      });
      if (!isSigned(signatures, commenter)) signatures.signed.push({ login: commenter, pr: number });
      if (commenter.toLowerCase() === pr.user.login.toLowerCase()) acknowledge = number;
      const open = await openPullRequests(github, owner, repo);
      numbers.push(...open.filter((p) => p.user.login.toLowerCase() === commenter.toLowerCase())
        .map((p) => p.number));
    }
  } else if (context.eventName === 'workflow_run') {
    workflowRun = context.payload.workflow_run;
    if (!workflowRun || workflowRun.event !== 'pull_request' || !workflowRun.head_sha) return;
    numbers = (workflowRun.pull_requests || []).map((p) => p.number);
    // Fork workflow events may omit pull_requests. Match only live PR heads;
    // never check out, import or execute files from the contributor's branch.
    if (!numbers.length) {
      const open = await openPullRequests(github, owner, repo);
      numbers = open.filter((p) => p.head.sha === workflowRun.head_sha).map((p) => p.number);
    }
  } else if (context.eventName === 'schedule' || context.eventName === 'workflow_dispatch') {
    const selected = String(context.payload.inputs?.pull_request_number || '').trim();
    numbers = selected ? [pullNumber(selected)]
      : (await openPullRequests(github, owner, repo)).map((p) => p.number);
  } else if (context.payload.pull_request) {
    // Retain support for callers using an existing direct PR event.
    numbers = [pullNumber(context.payload.pull_request.number)];
  }

  const failures = [];
  for (const number of new Set(numbers.map(pullNumber))) {
    try {
      await reconcilePullRequest({
        github, owner, repo, number, signatures, workflowRun, acknowledge, writer,
      });
    } catch (error) {
      core.error(`CLA reconciliation failed for PR #${number}: ${error.message}`);
      failures.push(number);
    }
  }
  if (failures.length) throw new Error(`CLA reconciliation failed for PRs: ${failures.map((n) => `#${n}`).join(', ')}`);
}

module.exports = {
  CLA_PHRASE,
  BOT_MARKER,
  readSignatures,
  isSigned,
  isBotLogin,
  buildRequestComment,
  run,
};
