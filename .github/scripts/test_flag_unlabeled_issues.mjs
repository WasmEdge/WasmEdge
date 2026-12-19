// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

import assert from 'node:assert/strict';
import { readFile } from 'node:fs/promises';
import test from 'node:test';

const workflow = await readFile(
  new URL('../workflows/flag-unlabeled-issues.yml', import.meta.url),
  'utf8',
);
const script = workflow.split('          script: |\n')[1];
assert.ok(script, 'expected the workflow to contain a github-script block');
const AsyncFunction = Object.getPrototypeOf(async function () {}).constructor;
const run = new AsyncFunction('github', 'context', script);
const params = { owner: 'WasmEdge', repo: 'WasmEdge', issue_number: 20 };

async function scenario({
  labels = [],
  state = 'open',
  author = 'contributor',
  payloadLabels = [],
  commentError,
} = {}) {
  const calls = [];
  const github = {
    rest: {
      issues: {
        get: async (input) => {
          assert.deepEqual(input, params);
          return { data: { state, labels, user: { login: author } } };
        },
        createComment: async (input) => {
          calls.push(['comment', input]);
          if (commentError) {
            throw commentError;
          }
        },
        update: async (input) => {
          calls.push(['update', input]);
        },
      },
    },
  };
  await run(github, {
    repo: { owner: params.owner, repo: params.repo },
    payload: { issue: { number: 20, labels: payloadLabels } },
  });
  return calls;
}

test('only triggers on newly opened issues with issues write permission', () => {
  assert.match(workflow, /on:\n  issues:\n    types: \[opened\]\n\npermissions: \{\}/);
  assert.match(workflow, /    permissions:\n      issues: write\n/);
  assert.doesNotMatch(workflow, /schedule:|workflow_dispatch:|contents:|OWNER_USER_IDS/);
});

test('comments with template guidance before closing an unlabeled issue', async () => {
  const calls = await scenario();
  assert.deepEqual(calls.map(([method]) => method), ['comment', 'update']);
  assert.match(
    calls[0][1].body,
    /Please follow the \[Issue Template\]\(https:\/\/github\.com\/WasmEdge\/WasmEdge\/issues\/new\/choose\) requirements/,
  );
  assert.deepEqual(calls[1][1], {
    ...params,
    state: 'closed',
    state_reason: 'not_planned',
  });
});

test('leaves currently labeled issues alone even with an unlabeled payload', async () => {
  assert.deepEqual(await scenario({ labels: [{ name: 'bug' }] }), []);
});

test('uses current labels rather than labels in the opened payload', async () => {
  const calls = await scenario({ payloadLabels: [{ name: 's-triage' }] });
  assert.equal(calls[1][0], 'update');
});

test('does not exempt maintainers from the label requirement', async () => {
  const calls = await scenario({ author: 'hydai' });
  assert.equal(calls[1][1].state, 'closed');
});

test('leaves already closed issues alone on reruns', async () => {
  assert.deepEqual(await scenario({ state: 'closed' }), []);
});

test('does not close the issue if posting the guidance fails', async () => {
  const error = new Error('comment failed');
  await assert.rejects(scenario({ commentError: error }), error);
});
