// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

import assert from 'node:assert/strict';
import { execFileSync } from 'node:child_process';
import { readFileSync, readdirSync } from 'node:fs';
import test from 'node:test';

import { pullRequestScope, selectPlugins } from './ci-builds.mjs';

const workflows = '.github/workflows/';
const readme = workflows + 'README.md';
const macos = workflows + 'reusable-build-extensions-on-macos.yml';
const linux = workflows + 'reusable-build-extensions-on-linux.yml';
const packageCheck = '.github/scripts/check_plugin_package.sh';
const { plugins } = JSON.parse(readFileSync(workflows + 'matrix-extensions.json'));

test('Core selects each platform by its full workflow name', () => {
  for (const file of readdirSync(workflows)) {
    const match = /^reusable-build-on-(.+)\.yml$/.exec(file);
    if (match) {
      assert.deepEqual(pullRequestScope([workflows + file, readme]), { platforms: [match[1]] });
    }
  }
  assert.deepEqual(pullRequestScope([
    workflows + 'reusable-build-on-windows-msvc.yml',
    workflows + 'reusable-build-on-windows.yml',
    workflows + 'wasi-testsuite.yml',
  ]), { platforms: ['windows-msvc', 'windows'] });
});

test('unknown paths and shared inputs keep the usual filters', () => {
  for (const paths of [
    [], [readme], [workflows + 'wasi-testsuite.yml'],
    [workflows + 'reusable-build-on-macos.yml', 'lib/api/wasmedge.cpp'],
    [workflows + 'reusable-build-on-new.yml'],
    [macos, 'cmake/Helper.cmake'], [linux, workflows + 'matrix-extensions.json'],
    [packageCheck, 'plugins/wasi_nn/wasinnfunc.cpp'], [macos, 'unknown'],
  ]) {
    assert.deepEqual(pullRequestScope(paths), {}, paths.join(', '));
  }
});

test('only Black requirements can skip installer integration tests', () => {
  const files = ['.github/requirements/black.in', '.github/requirements/black.txt'];
  assert.deepEqual(pullRequestScope(files), { black_only: true });
  assert.deepEqual(pullRequestScope([...files, 'utils/install.py']), {});
  assert.deepEqual(pullRequestScope([...files, workflows + 'test-installers.yml']), {});
});

test('extension workflows select all plugin builds for the affected OS', () => {
  for (const [file, os] of [[macos, 'macos'], [linux, 'linux']]) {
    const { extensions } = pullRequestScope([file, readme]);
    assert.deepEqual(extensions, [os]);
    for (const tag of new Set(plugins.flatMap(plugin => plugin.platforms))) {
      const matches = tag.startsWith('macos_') === (os === 'macos');
      assert.deepEqual(selectPlugins(plugins, extensions, tag),
        matches ? selectPlugins(plugins, ['all'], tag) : []);
    }
  }
});

test('the package check covers all Stable Diffusion builds, including CUDA', () => {
  const { extensions } = pullRequestScope([packageCheck, readme]);
  for (const tag of ['ubuntu2004_cuda11', 'ubuntu2004_cuda12', 'ubuntu_latest', 'macos_arm64']) {
    const selected = selectPlugins(plugins, extensions, tag);
    assert.equal(selected.length, 1);
    assert.equal(selected[0].dir, 'wasmedge_stablediffusion');
    assert.equal(Boolean(selected[0].testBin), !tag.includes('cuda'));
  }
  const combined = pullRequestScope([packageCheck, macos]).extensions;
  assert.deepEqual(selectPlugins(plugins, combined, 'macos_arm64'),
    selectPlugins(plugins, ['all'], 'macos_arm64'));
  assert.equal(selectPlugins(plugins, combined, 'ubuntu_latest').length, 1);
});

test('backend, shared WASI-NN and RPC filters stay distinct', () => {
  const names = (...filters) =>
    selectPlugins(plugins, filters, 'ubuntu_latest').map(entry => entry.plugin);
  assert.deepEqual(names('wasi_nn-ggml'), ['wasi_nn-ggml']);
  assert.deepEqual(names('wasi_nn'), names('all').filter(name => name.startsWith('wasi_nn-')));
  assert.deepEqual(names('wasi_nn_rpc', 'shared_cmake'), []);
  assert.deepEqual(names(), []);
});

test('the matrix command emits every platform, including empty selections', () => {
  for (const filters of [['all'], ['wasi_nn_rpc']]) {
    const output = execFileSync(process.execPath, ['.github/scripts/ci-builds.mjs', 'matrix'], {
      env: { ...process.env, FILTERS: JSON.stringify(filters) },
      encoding: 'utf8',
    });
    const rows = new Map(output.trim().split('\n').map(line => {
      const index = line.indexOf('=');
      return [line.slice(0, index), JSON.parse(line.slice(index + 1))];
    }));
    for (const tag of new Set(plugins.flatMap(plugin => plugin.platforms))) {
      const expected = plugins.filter(plugin => plugin.platforms.includes(tag))
        .map(({ platforms, ...entry }) => entry);
      assert.deepEqual(rows.get(tag), filters.includes('all') ? expected : []);
    }
  }
});
